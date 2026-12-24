#include "stdafx.h"
#include "upnp_handler.h"
#include "util/logs.hpp"

#include <miniwget.h>
#include <upnpcommands.h>

LOG_CHANNEL(upnp_log, "UPNP");

#ifdef RPCS3_PLATFORM_PS5
// RPCS3-PS5 (PS5SX3 TB19.9): one UPnP search for the title's whole run, on a thread of its own, instead of one on each game boot's own
// thread. Every boot waited for it: 8 s where no router answers (upnpDiscover's 2 s for each of its four device types: the owner's Pro
// on his PC's shared connection, 16 s for God of War: Ascension, which boots twice), and 75 s where the router saved in upnp.yml is on
// another network (miniwget's connect to it ends only with TCP's own timeout on the console: the owner's black screens after "launch
// game"). What the search finds stays for the run. A port mapping a game asks for before the search ended waits for it and goes to the
// router then; each handler (one a boot) takes its own mappings back when it goes, as upstream's does.
#include "ps5/logging/ps5_log.h"

#include <chrono>
#include <mutex>
#include <thread>
#include <vector>

namespace
{
	struct upnp_service
	{
		std::mutex mutex;
		bool started = false;          // the run's search began
		bool searching = false;        // and has not ended
		atomic_t<bool> active = false; // it found the router
		IGDdatas igd_data{};
		UPNPUrls igd_urls{};
		u64 next_owner = 1;

		struct mapping
		{
			u64 owner = 0; // the handler that asked for it (upnp_handler::m_owner)
			std::string addr;
			u16 internal_port = 0;
			std::string protocol;
			u16 external_port = 0; // 0: not at the router (the search had not ended, or the router took none)
		};

		std::vector<mapping> mappings;
	};

	// Never destroyed: the search's thread may outlive every handler, and the title's static destructors
	upnp_service& service()
	{
		static upnp_service* const s = new upnp_service;
		return *s;
	}

	// Upstream's add_port_redir: the external ports from the internal one up, the first the router takes (s.mutex held)
	void map_at_router(upnp_service& s, upnp_service::mapping& m)
	{
		const std::string internal_port_str = fmt::format("%d", m.internal_port);
		const u32 max_port = std::min(static_cast<u32>(m.internal_port) + 100, 0xFFFFu);
		int res = 0;

		for (u32 external_port = m.internal_port; external_port <= max_port; external_port++)
		{
			const std::string external_port_str = fmt::format("%d", external_port);
			res = UPNP_AddPortMapping(s.igd_urls.controlURL, s.igd_data.first.servicetype, external_port_str.c_str(), internal_port_str.c_str(), m.addr.c_str(), "RPCS3", m.protocol.c_str(), nullptr, nullptr);

			if (res == UPNPCOMMAND_SUCCESS)
			{
				m.external_port = static_cast<u16>(external_port);
				upnp_log.notice("Successfully bound %s:%d(%s) to IGD:%d", m.addr, m.internal_port, m.protocol, external_port);
				return;
			}
		}

		upnp_log.error("Failed to bind %s:%d(%s) to IGD:(%d=>%d): %d", m.addr, m.internal_port, m.protocol, m.internal_port, m.internal_port, res);
	}

	void unmap_at_router(upnp_service& s, u16 external_port, const std::string& protocol, bool verbose)
	{
		const std::string str_ext_port = fmt::format("%d", external_port);

		if (int res = UPNP_DeletePortMapping(s.igd_urls.controlURL, s.igd_data.first.servicetype, str_ext_port.c_str(), protocol.c_str(), nullptr); res != 0 && verbose)
			upnp_log.error("Failed to delete port mapping IGD:%s(%s): %d", str_ext_port, protocol, res);
	}

	// Upstream's upnp_enable, holding nothing while it waits on the network: the router upnp.yml saved, else a search
	void search(upnp_service& s)
	{
		const auto t0 = std::chrono::steady_clock::now();
		cfg_upnp cfg;
		cfg.load();

		IGDdatas data{};
		UPNPUrls urls{};
		bool found = false;

		const auto check_igd = [&](const char* url) -> bool
		{
			int desc_xml_size = 0;
			int status_code = 0;

			data = {};
			urls = {};

			char* desc_xml = static_cast<char*>(miniwget(url, &desc_xml_size, 1, &status_code));

			if (!desc_xml)
				return false;

			parserootdesc(desc_xml, desc_xml_size, &data);
			free(desc_xml);
			GetUPNPUrls(&urls, &data, url, 1);
			return true;
		};

		if (const std::string dev_url = cfg.get_device_url(); !dev_url.empty())
		{
			if (check_igd(dev_url.c_str()))
			{
				upnp_log.notice("Saved UPNP(%s) enabled", dev_url);
				found = true;
			}
			else
			{
				upnp_log.error("Saved UPNP(%s) isn't available anymore", dev_url);
			}
		}

		if (!found)
		{
			upnp_log.notice("Starting UPNP search");

			int upnperror = 0;

			if (UPNPDev* devlist = upnpDiscover(2000, nullptr, nullptr, 0, 0, 2, &upnperror))
			{
				const UPNPDev* dev = devlist;

				for (; dev; dev = dev->pNext)
				{
					if (strstr(dev->st, "InternetGatewayDevice"))
						break;
				}

				if (!dev)
				{
					upnp_log.error("No UPNP IGD device was found");
				}
				else if (check_igd(dev->descURL))
				{
					upnp_log.notice("Found UPnP device type:%s at %s", dev->st, dev->descURL);
					cfg.set_device_url(dev->descURL);
					cfg.save();
					found = true;
				}
				else
				{
					upnp_log.error("Failed to retrieve UPNP xml for %s", dev->descURL);
				}

				freeUPNPDevlist(devlist);
			}
			else
			{
				upnp_log.error("No UPNP device was found");
			}
		}

		const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
		std::lock_guard lock(s.mutex);
		s.searching = false;

		if (!found)
		{
			ps5::log::info("UPNP", "the search ended after %.1f s without a router: no port mappings this run", seconds);
			return;
		}

		s.igd_data = data;
		s.igd_urls = urls;
		s.active = true;
		usz waited = 0;

		for (upnp_service::mapping& m : s.mappings)
		{
			if (!m.external_port)
			{
				map_at_router(s, m);
				waited++;
			}
		}

		ps5::log::info("UPNP", "the search found the router after %.1f s; %zu port mapping(s) asked for meanwhile went to it", seconds, waited);
	}
}

upnp_handler::~upnp_handler()
{
	if (!m_owner)
		return;

	upnp_service& s = service();
	std::lock_guard lock(s.mutex);

	for (auto it = s.mappings.begin(); it != s.mappings.end();)
	{
		if (it->owner != m_owner)
		{
			++it;
			continue;
		}

		if (it->external_port && s.active)
			unmap_at_router(s, it->external_port, it->protocol, true);

		it = s.mappings.erase(it);
	}
}

void upnp_handler::upnp_enable()
{
	upnp_service& s = service();
	std::lock_guard lock(s.mutex);

	if (!m_owner)
		m_owner = s.next_owner++;

	if (s.started)
	{
		upnp_log.notice("This run's UPnP search %s", s.searching ? "still runs: a port mapping asked for meanwhile waits for it" :
			s.active ? "found the router" : "found none (no new search before the title starts again)");
		return;
	}

	s.started = true;
	s.searching = true;
	std::thread([] { search(service()); }).detach();
	ps5::log::info("UPNP", "the search for the router runs on a thread of its own: the game boots meanwhile");
}

void upnp_handler::add_port_redir(const std::string& addr, u16 internal_port, std::string_view protocol)
{
	if (!m_owner)
		return; // UPnP is off for this boot (upnp_enable was not called)

	upnp_service& s = service();
	std::lock_guard lock(s.mutex);

	for (const upnp_service::mapping& m : s.mappings)
	{
		if (m.owner == m_owner && m.internal_port == internal_port && m.protocol == protocol)
			return;
	}

	upnp_service::mapping& m = s.mappings.emplace_back();
	m.owner = m_owner;
	m.addr = addr;
	m.internal_port = internal_port;
	m.protocol = std::string(protocol);

	if (s.active)
		map_at_router(s, m);
	else if (s.searching)
		upnp_log.notice("Port %d(%s): mapped when the search finds the router", internal_port, protocol);
}

void upnp_handler::remove_port_redir(u16 internal_port, std::string_view protocol)
{
	if (!m_owner)
		return;

	upnp_service& s = service();
	std::lock_guard lock(s.mutex);

	const auto it = std::find_if(s.mappings.begin(), s.mappings.end(), [&](const upnp_service::mapping& m)
	{
		return m.owner == m_owner && m.internal_port == internal_port && m.protocol == protocol;
	});

	if (it == s.mappings.end())
	{
		if (s.active)
			upnp_log.error("tried to unbind port mapping %d to IGD(%s) but it isn't bound", internal_port, protocol);
		return;
	}

	if (it->external_port && s.active)
	{
		unmap_at_router(s, it->external_port, it->protocol, true);
		upnp_log.notice("Successfully deleted port mapping %d to IGD:%d(%s)", internal_port, it->external_port, protocol);
	}

	s.mappings.erase(it);
}

void upnp_handler::remove_port_redir_external(u16 external_port, std::string_view protocol, bool verbose)
{
	unmap_at_router(service(), external_port, std::string(protocol), verbose);
}

bool upnp_handler::is_active() const
{
	return m_owner && service().active.load();
}
#else
upnp_handler::~upnp_handler()
{
	std::lock_guard lock(m_mutex);

	for (const auto& [protocol, prot_bindings] : m_bindings)
	{
		for (const auto& [internal_port, external_port] : prot_bindings)
		{
			remove_port_redir_external(external_port, protocol);
		}
	}

	m_active = false;
}

void upnp_handler::upnp_enable()
{
	std::lock_guard lock(m_mutex);

	m_cfg.load();

	auto check_igd = [&](const char* url) -> bool
	{
		int desc_xml_size = 0;
		int status_code = 0;

		m_igd_data = {};
		m_igd_urls = {};

		char* desc_xml = static_cast<char*>(miniwget(url, &desc_xml_size, 1, &status_code));

		if (!desc_xml)
			return false;

		parserootdesc(desc_xml, desc_xml_size, &m_igd_data);
		free(desc_xml);
		desc_xml = nullptr;
		GetUPNPUrls(&m_igd_urls, &m_igd_data, url, 1);

		return true;
	};

	std::string dev_url = m_cfg.get_device_url();

	if (!dev_url.empty())
	{
		if (check_igd(dev_url.c_str()))
		{
			upnp_log.notice("Saved UPNP(%s) enabled", dev_url);
			m_active = true;
			return;
		}

		upnp_log.error("Saved UPNP(%s) isn't available anymore", dev_url);
	}

	upnp_log.notice("Starting UPNP search");

	int upnperror = 0;
	UPNPDev* devlist = upnpDiscover(2000, nullptr, nullptr, 0, 0, 2, &upnperror);

	if (!devlist)
	{
		upnp_log.error("No UPNP device was found");
		return;
	}

	const UPNPDev* dev = devlist;
	for (; dev; dev = dev->pNext)
	{
		if (strstr(dev->st, "InternetGatewayDevice"))
			break;
	}

	if (dev)
	{
		int desc_xml_size = 0;
		int status_code = 0;
		char* desc_xml = static_cast<char*>(miniwget(dev->descURL, &desc_xml_size, 1, &status_code));

		if (desc_xml)
		{
			parserootdesc(desc_xml, desc_xml_size, &m_igd_data);
			free(desc_xml);
			desc_xml = nullptr;
			GetUPNPUrls(&m_igd_urls, &m_igd_data, dev->descURL, 1);

			upnp_log.notice("Found UPnP device type:%s at %s", dev->st, dev->descURL);

			m_cfg.set_device_url(dev->descURL);
			m_cfg.save();

			m_active = true;
		}
		else
		{
			upnp_log.error("Failed to retrieve UPNP xml for %s", dev->descURL);
		}
	}
	else
	{
		upnp_log.error("No UPNP IGD device was found");
	}

	freeUPNPDevlist(devlist);
}

void upnp_handler::add_port_redir(const std::string& addr, u16 internal_port, std::string_view protocol)
{
	if (!m_active)
		return;

	const std::string protocol_str(protocol);

	std::lock_guard lock(m_mutex);

	if (m_bindings[protocol_str].contains(internal_port))
		return;

	const std::string internal_port_str = fmt::format("%d", internal_port);
	const u32 max_port = std::min(static_cast<u32>(internal_port) + 100, 0xFFFFu);
	int res = 0;

	for (u32 external_port = internal_port; external_port <= max_port; external_port++)
	{
		std::string external_port_str = fmt::format("%d", external_port);
		res = UPNP_AddPortMapping(m_igd_urls.controlURL, m_igd_data.first.servicetype, external_port_str.c_str(), internal_port_str.c_str(), addr.c_str(), "RPCS3", protocol_str.c_str(), nullptr, nullptr);
		if (res == UPNPCOMMAND_SUCCESS)
		{
			m_bindings[protocol_str][static_cast<u16>(internal_port)] = external_port;
			upnp_log.notice("Successfully bound %s:%d(%s) to IGD:%d", addr, internal_port, protocol, external_port);
			return;
		}

		// need more testing, may vary per router, etc, for now assume port conflict silently
		// else if (res != 718) // ConflictInMappingEntry
		// {
		// 	upnp_log.error("Failed to bind %s:%d(%s) to IGD:%d: %d", addr, internal_port, protocol, external_port, res);
		// 	return;
		// }
	}

	upnp_log.error("Failed to bind %s:%d(%s) to IGD:(%d=>%d): %d", addr, internal_port, protocol, internal_port, internal_port, res);
}

void upnp_handler::remove_port_redir(u16 internal_port, std::string_view protocol)
{
	if (!m_active)
		return;

	std::lock_guard lock(m_mutex);

	const std::string protocol_str(protocol);

	if (!m_bindings.contains(protocol_str) || !::at32(m_bindings, protocol_str).contains(internal_port))
	{
		upnp_log.error("tried to unbind port mapping %d to IGD(%s) but it isn't bound", internal_port, protocol);
		return;
	}

	const u16 external_port = ::at32(::at32(m_bindings, protocol_str), internal_port);

	remove_port_redir_external(external_port, protocol);

	ensure(::at32(m_bindings, protocol_str).erase(internal_port));
	upnp_log.notice("Successfully deleted port mapping %d to IGD:%d(%s)", internal_port, external_port, protocol);
}

void upnp_handler::remove_port_redir_external(u16 external_port, std::string_view protocol, bool verbose)
{
	const std::string str_ext_port = fmt::format("%d", external_port);
	const std::string protocol_str(protocol);

	if (int res = UPNP_DeletePortMapping(m_igd_urls.controlURL, m_igd_data.first.servicetype, str_ext_port.c_str(), protocol_str.c_str(), nullptr); res != 0 && verbose)
		upnp_log.error("Failed to delete port mapping IGD:%s(%s): %d", str_ext_port, protocol, res);
}

bool upnp_handler::is_active() const
{
	return m_active;
}
#endif
