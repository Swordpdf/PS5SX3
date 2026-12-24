#include "Emu/Cell/Modules/sceNp.h"
#include "stdafx.h"
#include "util/types.hpp"
#include "util/cctype.hpp"
#include "Utilities/StrUtil.h"
#include "rpcn_client.h"

#include <random>

#ifdef _WIN32
#include <WS2tcpip.h>
#endif

LOG_CHANNEL(rpcn_log, "rpcn");

namespace np
{
	std::string ip_to_string(u32 ip_addr)
	{
		char ip_str[16]{};

		inet_ntop(AF_INET, &ip_addr, ip_str, sizeof(ip_str));
		return std::string(ip_str);
	}

	std::string ether_to_string(const std::array<u8, 6>& ether)
	{
		return fmt::format("%02X:%02X:%02X:%02X:%02X:%02X", ether[0], ether[1], ether[2], ether[3], ether[4], ether[5]);
	}

	bool validate_communication_id(const SceNpCommunicationId& com_id)
	{
		return std::all_of(com_id.data, com_id.data + 9, [](char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z'); }) && com_id.num <= 99;
	}

	std::string communication_id_to_string(const SceNpCommunicationId& communicationId)
	{
		std::string_view com_id_data(communicationId.data, 9);
		return fmt::format("%s_%02d", com_id_data, communicationId.num);
	}

	std::optional<SceNpCommunicationId> string_to_communication_id(std::string_view str)
	{
		SceNpCommunicationId id{};

		const auto split_id = fmt::split_sv(str, {"_"});

		if (split_id.size() != 2 || split_id[0].length() != 9 || split_id[1].length() != 2 || !utils::isdigit(split_id[1][0]) || !utils::isdigit(split_id[1][1]))
		{
			rpcn_log.error("Tried to parse an invalid communication_id!");
			return std::nullopt;
		}

		strcpy_trunc(id.data, split_id[0]);
		id.num = std::stoi(std::string(split_id[1]));

		return id;
	}

	void strings_to_userinfo(std::string_view npid, std::string_view online_name, std::string_view avatar_url, SceNpUserInfo& user_info)
	{
		memset(&user_info, 0, sizeof(user_info));
		strcpy_trunc(user_info.userId.handle.data, npid);
		strcpy_trunc(user_info.name.data, online_name);
		strcpy_trunc(user_info.icon.data, avatar_url);
	}

	template <typename T>
	void onlinedata_to_presencedetails(const rpcn::friend_online_data& data, bool same_context, T& details)
	{
		memset(&details, 0, sizeof(T));
		details.state = data.online ? (same_context ? SCE_NP_BASIC_PRESENCE_STATE_IN_CONTEXT : SCE_NP_BASIC_PRESENCE_STATE_OUT_OF_CONTEXT) : SCE_NP_BASIC_PRESENCE_STATE_OFFLINE;
		strcpy_trunc(details.title, data.pr_title);
		strcpy_trunc(details.status, data.pr_status);
		strcpy_trunc(details.comment, data.pr_comment);
		details.size = std::min<u32>(::size32(data.pr_data), SCE_NP_BASIC_MAX_PRESENCE_SIZE);
		std::memcpy(details.data, data.pr_data.data(), details.size);

		if constexpr (std::is_same_v<T, SceNpBasicPresenceDetails2>)
		{
			details.struct_size = sizeof(SceNpBasicPresenceDetails2);
		}
	}

	template void onlinedata_to_presencedetails<SceNpBasicPresenceDetails>(const rpcn::friend_online_data& data, bool same_context, SceNpBasicPresenceDetails& details);
	template void onlinedata_to_presencedetails<SceNpBasicPresenceDetails2>(const rpcn::friend_online_data& data, bool same_context, SceNpBasicPresenceDetails2& details);

	void string_to_npid(std::string_view str, SceNpId& npid)
	{
		memset(&npid, 0, sizeof(npid));
		strcpy_trunc(npid.handle.data, str);
		// npid->reserved[0] = 1;
	}

	std::string npid_to_string(const SceNpId& npid)
	{
		char npid_str[17]{};
		std::memcpy(npid_str, npid.handle.data, 16);
		return std::string(npid_str);
	}

#ifdef RPCS3_PLATFORM_PS5
	namespace
	{
		std::string log_tag(const char* kind, std::string_view value)
		{
			if (value.empty())
			{
				return "(none)";
			}

			static const u64 salt = []
			{
				std::random_device rd;
				return (static_cast<u64>(rd()) << 32) | rd();
			}();

			u64 h = 0xcbf29ce484222325ull ^ salt;

			for (const char c : value)
			{
				h = (h ^ static_cast<u8>(c)) * 0x100000001b3ull;
			}

			return fmt::format("%s-%04x", kind, static_cast<u32>((h >> 32) ^ h) & 0xffff);
		}
	}

	std::string log_npid(const SceNpId& npid)
	{
		return log_tag("player", npid_to_string(npid));
	}

	std::string log_name(std::string_view name)
	{
		return log_tag("name", name.substr(0, name.find('\0')));
	}

	std::string log_ip(u32 addr)
	{
		u8 b[4];
		std::memcpy(b, &addr, 4);

		if (addr == 0)
			return "(no address)";
		if (b[0] == 127)
			return "(loopback)";
		if (b[0] == 10 || (b[0] == 172 && (b[1] & 0xf0) == 16) || (b[0] == 192 && b[1] == 168) || (b[0] == 169 && b[1] == 254) || (b[0] == 100 && (b[1] & 0xc0) == 64))
			return "(LAN address)";

		return "(internet address)";
	}

	std::string log_text(std::string_view text)
	{
		return fmt::format("(%u bytes)", static_cast<u32>(text.size()));
	}
#else
	std::string log_npid(const SceNpId& npid)
	{
		return npid_to_string(npid);
	}

	std::string log_name(std::string_view name)
	{
		return std::string(name.substr(0, name.find('\0')));
	}

	std::string log_ip(u32 addr)
	{
		return ip_to_string(addr);
	}

	std::string log_text(std::string_view text)
	{
		return std::string(text);
	}
#endif

	void string_to_online_name(std::string_view str, SceNpOnlineName& online_name)
	{
		memset(&online_name, 0, sizeof(online_name));
		strcpy_trunc(online_name.data, str);
	}

	void string_to_avatar_url(std::string_view str, SceNpAvatarUrl& avatar_url)
	{
		memset(&avatar_url, 0, sizeof(avatar_url));
		strcpy_trunc(avatar_url.data, str);
	}

	bool is_valid_npid(const SceNpId& npid)
	{
		if (!std::all_of(npid.handle.data, npid.handle.data + 16, [](char c) { return utils::isalnum(c) || c == '-' || c == '_' || c == 0; } )
			|| npid.handle.data[16] != 0
			|| !std::all_of(npid.handle.dummy, npid.handle.dummy + 3, [](char val) { return val == 0; }) )
		{
			return false;
		}

		return true;
	}

	bool is_same_npid(const SceNpId& npid_1, const SceNpId& npid_2)
	{
		// Unknown what this constant means
		// if (id1->reserved[0] != 1 || id2->reserved[0] != 1)
		// {
		// 	return SCE_NP_UTIL_ERROR_INVALID_NP_ID;
		// }

		if (strncmp(npid_1.handle.data, npid_2.handle.data, 16) == 0) // || id1->unk1[0] != id2->unk1[0])
		{
			return true;
		}

		// if (id1->unk1[1] != id2->unk1[1])
		// {
		// 	// If either is zero they match
		// 	if (id1->opt[4] && id2->opt[4])
		// 	{
		// 		return SCE_NP_UTIL_ERROR_NOT_MATCH;
		// 	}
		// }

		return false;
	}
}
