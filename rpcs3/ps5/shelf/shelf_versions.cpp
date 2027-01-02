// RPCS3-PS5 launcher: a game's version (PS5SX3 TB15.3, AI-assisted; see shelf_versions.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "shelf_versions.h"

#include "ps5/filesystem/ps5_entry.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <sys/stat.h>
#include <unistd.h>

namespace shelf
{
	namespace
	{
		std::vector<std::string> lines_of(const std::string& text)
		{
			std::vector<std::string> out;
			size_t at = 0;

			while (at < text.size())
			{
				const size_t end = std::min(text.find('\n', at), text.size());
				std::string line = text.substr(at, end - at);

				if (!line.empty() && line.back() == '\r')
				{
					line.pop_back();
				}

				out.push_back(std::move(line));
				at = end + 1;
			}

			return out;
		}

		// "key rest of the line" -> true with the rest, for a line starting with key and a space.
		bool field(const std::string& line, const char* key, std::string& rest)
		{
			const std::string k = std::string(key) + " ";

			if (line.compare(0, k.size(), k) != 0)
			{
				return false;
			}

			rest = line.substr(k.size());
			return true;
		}

		std::string parent_of(const std::string& path)
		{
			const size_t slash = path.find_last_of('/');
			return slash == std::string::npos ? std::string() : path.substr(0, slash);
		}

		std::string with_slash(std::string dir)
		{
			if (!dir.empty() && dir.back() != '/')
			{
				dir += '/';
			}

			return dir;
		}

		// PS5SX3 TB18.1: lstat() where it answers, else stat() (ps5/filesystem/ps5_entry.h). lstat() alone fails for every path in the
		// title on the console, so every file and folder was "not there": Game version moved nothing, did not set the game's folder aside before
		// a kept version came back whole (Resistance 3: the rename then failed with ENOTEMPTY), and left the disc's lock files where they were.
		bool lexists(const std::string& path, struct stat* st_out = nullptr)
		{
			struct stat st{};

			if (!ps5::entry::stat_of(path, st))
			{
				return false;
			}

			if (st_out)
			{
				*st_out = st;
			}

			return true;
		}

		bool copy_file(const std::string& from, const std::string& to)
		{
			const int in = ::open(from.c_str(), O_RDONLY);

			if (in < 0)
			{
				return false;
			}

			const std::string tmp = to + ".new";
			const int out = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);

			if (out < 0)
			{
				const int e = errno;
				::close(in);
				errno = e;
				return false;
			}

			char buf[1 << 16];
			bool ok = true;

			for (;;)
			{
				const ssize_t n = ::read(in, buf, sizeof(buf));

				if (n == 0)
				{
					break;
				}

				if (n < 0 || ::write(out, buf, static_cast<size_t>(n)) != n)
				{
					ok = false;
					break;
				}
			}

			const int e = errno;
			::close(in);
			ok = ::close(out) == 0 && ok;
			ok = ok && ::rename(tmp.c_str(), to.c_str()) == 0;

			if (!ok)
			{
				::unlink(tmp.c_str());
				errno = e ? e : EIO;
			}

			return ok;
		}

		// PS5SX3 TB18.1: a folder is gone into only when it is no link (ps5_entry.h real_folder(): readdir()'s type, lstat(), realpath()); anything
		// else is listed, and moves as itself (rename() of a link moves the link), a folder that may be a link too. TB15.3 asked lstat() alone,
		// which fails for every entry in the title on the console: nothing was listed, so nothing moved.
		void walk(const std::string& dir, const std::string& rel, std::vector<std::string>& out, uint64_t* bytes, int depth = 0)
		{
			ps5::entry::name_list names;

			if (depth > 64 || !ps5::entry::read_names(dir, names))
			{
				return;
			}

			std::sort(names.begin(), names.end());

			for (const auto& [name, type] : names)
			{
				const std::string path = dir + "/" + name;
				struct stat st{};
				bool by_stat = false;

				if (!ps5::entry::stat_of(path, st, &by_stat))
				{
					if (!by_stat)
					{
						continue; // (gone since the listing)
					}

					st = {}; // (listed, and stat() does not see it: a link whose target is not there)
				}

				if (ps5::entry::real_folder(path, type) == ps5::entry::folder_answer::folder)
				{
					walk(path, rel + name + "/", out, bytes, depth + 1);
				}
				else
				{
					out.push_back(rel + name);

					if (bytes)
					{
						*bytes += static_cast<uint64_t>(st.st_size);
					}
				}
			}
		}

		// A version's place among others: by number, then as text.
		bool version_less(const std::string& a, const std::string& b)
		{
			const double va = version_value(a), vb = version_value(b);

			if (std::fabs(va - vb) > 1e-9)
			{
				return va < vb;
			}

			return a < b;
		}
	}

	// ---- versions as text ----

	double version_value(const std::string& v)
	{
		if (v.empty())
		{
			return -1.0;
		}

		char* end = nullptr;
		const double value = std::strtod(v.c_str(), &end);
		return end == v.c_str() + v.size() && value >= 0.0 ? value : -1.0;
	}

	bool same_version(const std::string& a, const std::string& b)
	{
		const double va = version_value(a), vb = version_value(b);

		if (va >= 0.0 && vb >= 0.0)
		{
			return std::fabs(va - vb) < 1e-9;
		}

		return a == b;
	}

	std::string version_shown(const std::string& v)
	{
		std::string out = v;

		while (out.size() > 1 && out[0] == '0' && out[1] >= '0' && out[1] <= '9')
		{
			out.erase(0, 1);
		}

		return out;
	}

	// ---- the pin ----

	version_pin parse_pin(const std::string& text)
	{
		version_pin pin;

		for (const std::string& line : lines_of(text))
		{
			std::string rest;

			if (field(line, "pin", rest))
			{
				while (!rest.empty() && rest.back() == ' ')
				{
					rest.pop_back();
				}

				if (rest == "base")
				{
					pin = {true, true, {}};
				}
				else if (version_value(rest) >= 0.0)
				{
					pin = {true, false, rest};
				}
			}
		}

		return pin;
	}

	std::string format_pin(const version_pin& pin, const std::string& title_id, const std::string& title)
	{
		std::string out = "# PS5SX3: the version " + title_id + (title.empty() ? std::string() : " (" + title + ")") +
			" is kept at, chosen on the shelf (Triangle > Game version; \"Newest\" there removes this file).\n"
			"# \"pin base\": the game's own version (the disc's), no update; \"pin 01.05\": that update. The automatic updates leave the game alone.\n";

		if (pin.set)
		{
			out += pin.base ? std::string("pin base\n") : "pin " + pin.version + "\n";
		}

		return out;
	}

	bool pin_allows(const version_pin& pin, const std::string& version)
	{
		if (!pin.set)
		{
			return true;
		}

		if (pin.base)
		{
			return false;
		}

		const double v = version_value(version), p = version_value(pin.version);
		return v >= 0.0 && p >= 0.0 && v <= p + 1e-9;
	}

	// ---- the frame-rate patch's hold (PS5SX3 TB18.1) ----

	bool fps_patch_fits(const fps_patch& patch, const std::string& version)
	{
		return std::any_of(patch.versions.begin(), patch.versions.end(), [&](const std::string& v) { return v == "All" || same_version(v, version); });
	}

	update_hold decide_update_hold(bool on, const version_pin& pin, const std::vector<fps_patch>& patches, const std::string& current,
		const std::vector<std::string>& updates, const std::vector<fps_patch>& needed)
	{
		update_hold h;

		// (a version chosen by hand: the updates follow the pin; the Recommended settings off: no frame-rate patch is on)
		if (!on || pin.set || updates.empty() || version_value(current) < 0.0)
		{
			return h;
		}

		// A frame-rate patch fits the version the game runs now, and none fits the version the updates would take it to (another patch that
		// fits that version keeps the game's frame rate: no hold).
		const auto fits_one = [&](const std::string& v)
		{
			return std::any_of(patches.begin(), patches.end(), [&](const fps_patch& p) { return fps_patch_fits(p, v); });
		};

		std::string last;

		for (const std::string& v : updates)
		{
			if (last.empty() || version_less(last, v))
			{
				last = v;
			}
		}

		if (!fits_one(current) || fits_one(last))
		{
			return h;
		}

		// PS5SX3 TB21: a patch the game needs to run is made for the newest version and not for the one it runs now (God of War: Ascension's
		// eviction guard at 1.12, the game at 1.04): the updates go in (one for every version, "All", fits both and changes nothing).
		if (std::any_of(needed.begin(), needed.end(), [&](const fps_patch& p) { return fps_patch_fits(p, last) && !fps_patch_fits(p, current); }))
		{
			return h;
		}

		// Held at the newest version a patch fits: the one now, or an update's on the way.
		h.held = true;
		h.keep = current;
		h.past = last;

		for (const std::string& v : updates)
		{
			if (version_value(v) > version_value(h.keep) + 1e-9 && fits_one(v))
			{
				h.keep = v;
			}
		}

		for (const fps_patch& p : patches)
		{
			if (fps_patch_fits(p, h.keep))
			{
				h.patch = p.name;
				h.fits = p.versions;
				std::sort(h.fits.begin(), h.fits.end(), version_less);
				break;
			}
		}

		return h;
	}

	bool hold_allows(const update_hold& hold, const std::string& version)
	{
		if (!hold.held)
		{
			return true;
		}

		const double v = version_value(version);
		return v >= 0.0 && v <= version_value(hold.keep) + 1e-9;
	}

	std::string versions_words(const std::vector<std::string>& versions)
	{
		std::string out;

		for (size_t i = 0; i < versions.size(); i++)
		{
			const std::string word = versions[i] == "All" ? std::string("every version") : version_shown(versions[i]);
			out += i == 0 ? word : (i + 1 == versions.size() ? " and " : ", ") + word;
		}

		return out;
	}

	// ---- the records ----

	version_chain parse_chain(const std::string& text)
	{
		version_chain c;

		for (const std::string& line : lines_of(text))
		{
			std::string rest;

			if (field(line, "from", rest))
			{
				c.from_base = rest == "base";
			}
			else if (field(line, "base", rest))
			{
				c.base = rest.empty() ? "-" : rest;
			}
			else if (field(line, "expect", rest))
			{
				c.expect = rest.empty() ? "-" : rest;
			}
			else if (field(line, "installed", rest) && !rest.empty())
			{
				c.versions.push_back(rest);
			}
			else if (field(line, "trying", rest))
			{
				c.trying = rest;
			}
		}

		return c;
	}

	std::string format_chain(const version_chain& c, const std::string& title_id)
	{
		std::string out = "# PS5SX3: the updates installed into dev_hdd0/game/" + title_id + "/ with their file lists (lists/), for Triangle > Game version.\n";
		out += c.from_base ? "from base\n" : "from unknown\n";
		out += "base " + (c.base.empty() ? std::string("-") : c.base) + "\n";
		out += "expect " + (c.expect.empty() ? std::string("-") : c.expect) + "\n";

		for (const std::string& v : c.versions)
		{
			out += "installed " + v + "\n";
		}

		return c.trying.empty() ? out : out + "trying " + c.trying + "\n";
	}

	bool chain_holds(const version_chain& chain, const std::string& sfo_now)
	{
		return chain.from_base && chain.expect == (sfo_now.empty() ? std::string("-") : sfo_now);
	}

	version_files parse_version_files(const std::string& text)
	{
		version_files l;

		for (const std::string& line : lines_of(text))
		{
			std::string rest;

			if (field(line, "version", rest))
			{
				l.version = rest;
			}
			else if (field(line, "content", rest))
			{
				l.content_id = rest;
			}
			else if (field(line, "dir", rest) && !rest.empty())
			{
				l.dirs.push_back(rest);
			}
			else if (field(line, "file", rest) && !rest.empty())
			{
				l.files.push_back(rest);
			}
			else if (field(line, "original", rest) && !rest.empty())
			{
				l.originals.push_back(rest);
			}
		}

		return l;
	}

	std::string format_version_files(const version_files& l)
	{
		std::string out = "# PS5SX3: what the update writes into dev_hdd0/game/<ID>/ (from its package), and the game's own files it wrote over (originals/).\n";
		out += "version " + l.version + "\n";

		if (!l.content_id.empty())
		{
			out += "content " + l.content_id + "\n";
		}

		for (const std::string& d : l.dirs)
		{
			out += "dir " + d + "\n";
		}

		for (const std::string& f : l.files)
		{
			out += "file " + f + "\n";
		}

		for (const std::string& f : l.originals)
		{
			out += "original " + f + "\n";
		}

		return out;
	}

	std::vector<std::string> union_files(const std::vector<version_files>& lists)
	{
		std::set<std::string> seen;
		std::vector<std::string> out;

		for (const version_files& l : lists)
		{
			for (const std::string& f : l.files)
			{
				if (seen.insert(f).second)
				{
					out.push_back(f);
				}
			}
		}

		return out;
	}

	version_files without_originals(version_files list)
	{
		const std::set<std::string> own(list.originals.begin(), list.originals.end());
		std::erase_if(list.files, [&](const std::string& f) { return own.contains(f); });
		return list;
	}

	std::vector<std::string> union_dirs(const std::vector<version_files>& lists)
	{
		std::set<std::string> seen;

		for (const version_files& l : lists)
		{
			for (const std::string& d : l.dirs)
			{
				seen.insert(d);
			}

			// (the folders of the files too: a package need not list them)
			for (const std::string& f : l.files)
			{
				for (std::string p = parent_of(f); !p.empty(); p = parent_of(p))
				{
					seen.insert(p);
				}
			}
		}

		std::vector<std::string> out(seen.begin(), seen.end());
		std::sort(out.begin(), out.end(), [](const std::string& a, const std::string& b)
		{
			const auto depth = [](const std::string& s) { return std::count(s.begin(), s.end(), '/'); };
			return depth(a) != depth(b) ? depth(a) > depth(b) : a < b;
		});
		return out;
	}

	kept_info parse_kept(const std::string& text)
	{
		kept_info k;

		for (const std::string& line : lines_of(text))
		{
			std::string rest;

			if (field(line, "kind", rest))
			{
				k.folder = rest == "folder";
			}
			else if (field(line, "version", rest))
			{
				k.version = rest;
			}
		}

		return k;
	}

	std::string format_kept(const kept_info& k)
	{
		return std::string("# PS5SX3: a version of the game set aside by Triangle > Game version (choosing it there puts it back).\n") +
			(k.folder ? "kind folder\n" : "kind files\n") + "version " + k.version + "\n";
	}

	// ---- the plan ----

	version_plan plan_version(const version_facts& f, const version_row& row)
	{
		version_plan p;

		const auto offer_of = [&](const std::string& v) -> const version_offer*
		{
			for (const version_offer& o : f.offers)
			{
				if (same_version(o.version, v))
				{
					return &o;
				}
			}

			return nullptr;
		};

		std::string target;

		if (row.kind == version_row_kind::newest)
		{
			p.newest = true;

			for (const version_offer& o : f.offers)
			{
				if ((o.listed || o.downloaded || o.kept) && (target.empty() || version_less(target, o.version)))
				{
					target = o.version;
				}
			}

			if (target.empty() || (!f.installed.empty() && version_value(target) <= version_value(f.installed) + 1e-9))
			{
				p.pin_only = true;
				p.target = f.installed;
				return p;
			}
		}
		else if (row.kind == version_row_kind::base)
		{
			p.pin = {true, true, {}};
		}
		else
		{
			p.pin = {true, false, row.version};
			target = row.version;
		}

		p.target = target;

		if (target.empty() ? f.installed.empty() : same_version(target, f.installed))
		{
			p.pin_only = true;
			return p;
		}

		const double base = version_value(f.base_version);
		const double cur = f.installed.empty() ? -1.0 : version_value(f.installed);
		const double tgt = target.empty() ? -1.0 : version_value(target);
		const bool down = !f.installed.empty() && (target.empty() || tgt < cur - 1e-9);

		// How the version installed now would be set aside.
		std::string aside_refused;
		aside_how aside_kind = aside_how::none;

		if (!f.installed.empty())
		{
			if (f.tracked)
			{
				aside_kind = aside_how::files;
			}
			else if (f.disc)
			{
				aside_kind = aside_how::folder;
			}
			else
			{
				aside_refused = version_reason::untracked_installed;
			}
		}

		const version_offer* o = target.empty() ? nullptr : offer_of(target);
		// A kept version's files go back over the game as it is without updates: not over a folder set aside whole (its own data is not there
		// until the disc installs it again), unless the kept version is a whole folder itself.
		const bool restorable = o && o->kept && (aside_kind != aside_how::folder || o->kept_folder);

		// The updates from `from` (excluded) up to the target, all of them on the list or on the console.
		const auto install_range = [&](double from) -> bool
		{
			std::vector<const version_offer*> range;

			for (const version_offer& x : f.offers)
			{
				const double v = version_value(x.version);

				if (v > from + 1e-9 && v <= tgt + 1e-9 && (base < 0.0 || v > base + 1e-9))
				{
					range.push_back(&x);
				}
			}

			std::sort(range.begin(), range.end(), [](const version_offer* a, const version_offer* b) { return version_less(a->version, b->version); });

			for (const version_offer* x : range)
			{
				if (!x->listed && !x->downloaded)
				{
					return false;
				}
			}

			for (const version_offer* x : range)
			{
				p.install.push_back(x->version);

				if (!x->downloaded)
				{
					p.download_bytes += x->bytes;
				}
			}

			return !range.empty() && same_version(range.back()->version, target);
		};

		if (down)
		{
			if (!aside_refused.empty())
			{
				p.refused = aside_refused;
				return p;
			}

			p.aside = aside_kind;
			p.aside_version = f.installed;

			if (!target.empty())
			{
				if (restorable)
				{
					p.restore = target;
				}
				else if (!install_range(-1.0))
				{
					p.install.clear();
					p.download_bytes = 0;

					if (o && o->kept)
					{
						p.restore = target; // (its files over the folder the disc fills again: the best there is)
					}
					else
					{
						p.refused = version_reason::missing_update;
						return p;
					}
				}
			}
		}
		else
		{
			if (restorable && aside_refused.empty())
			{
				p.aside = aside_kind;
				p.aside_version = f.installed;
				p.restore = target;
			}
			else if (!install_range(f.installed.empty() ? -1.0 : cur))
			{
				p.install.clear();
				p.download_bytes = 0;
				p.refused = version_reason::missing_update;
				return p;
			}
		}

		if (f.disc && !f.disc_started && (!p.install.empty() || !p.restore.empty()))
		{
			p.refused = version_reason::start_disc_first;
			p.install.clear();
			p.restore.clear();
			p.aside = aside_how::none;
			p.download_bytes = 0;
		}

		return p;
	}

	version_menu build_version_menu(const version_facts& f)
	{
		version_menu m;
		m.key = f.key;
		m.title = f.title;
		m.title_id = f.title_id;
		m.disc = f.disc;
		m.installed = f.installed;
		m.base_version = f.base_version;

		const auto finish = [&](version_row r)
		{
			const version_plan p = plan_version(f, r);
			r.enabled = p.refused.empty();
			r.why = p.refused;
			r.download_bytes = p.download_bytes;
			m.rows.push_back(std::move(r));
		};

		// Newest: the newest version known.
		{
			version_row r;
			r.kind = version_row_kind::newest;
			r.chosen = !f.pin.set;

			for (const version_offer& o : f.offers)
			{
				if (r.version.empty() || version_less(r.version, o.version))
				{
					r.version = o.version;
				}
			}

			if (r.version.empty() || (!f.installed.empty() && version_value(r.version) < version_value(f.installed)))
			{
				r.version = f.installed;
			}

			r.installed = r.version.empty() ? f.installed.empty() : same_version(r.version, f.installed);
			finish(r);
		}

		// The game's own version.
		{
			version_row r;
			r.kind = version_row_kind::base;
			r.version = f.base_version;
			r.installed = f.installed.empty();
			r.chosen = f.pin.set && f.pin.base;
			finish(r);
		}

		// The updates, oldest first (the one installed too when no offer has it: an update no longer listed, or the disc's own).
		std::vector<version_offer> offers;
		const double base = version_value(f.base_version);

		for (const version_offer& o : f.offers)
		{
			if (base < 0.0 || version_value(o.version) > base + 1e-9 || o.kept)
			{
				offers.push_back(o);
			}
		}

		if (!f.installed.empty() && std::none_of(offers.begin(), offers.end(), [&](const version_offer& o) { return same_version(o.version, f.installed); }))
		{
			version_offer o;
			o.version = f.installed;
			offers.push_back(o);
		}

		std::sort(offers.begin(), offers.end(), [](const version_offer& a, const version_offer& b) { return version_less(a.version, b.version); });

		for (const version_offer& o : offers)
		{
			version_row r;
			r.kind = version_row_kind::version;
			r.version = o.version;
			r.installed = same_version(o.version, f.installed);
			r.chosen = f.pin.set && !f.pin.base && same_version(f.pin.version, o.version);
			r.kept = o.kept;
			r.downloaded = o.downloaded;
			finish(r);
		}

		if (!f.list_ok)
		{
			m.note = version_reason::no_list;
		}
		else if (std::none_of(f.offers.begin(), f.offers.end(), [](const version_offer& o) { return o.listed; }))
		{
			m.note = version_reason::no_updates;
		}

		// PS5SX3 TB18.1: the versions the game's frame-rate patch fits (a row names the first patch that fits its version), and a line when the
		// automatic updates keep the game at the last of them (decide_update_hold with Sony's list), or when the game is past them now.
		if (!f.fps.empty())
		{
			for (version_row& r : m.rows)
			{
				for (const fps_patch& p : f.fps)
				{
					if (!r.version.empty() && fps_patch_fits(p, r.version))
					{
						r.fps_patch = p.name;
						break;
					}
				}
			}

			const std::string now = f.installed.empty() ? f.base_version : f.installed;
			std::vector<std::string> updates;

			for (const version_offer& o : f.offers)
			{
				if (o.listed && version_value(o.version) > version_value(now) + 1e-9)
				{
					updates.push_back(o.version);
				}
			}

			const bool fits_now = std::any_of(f.fps.begin(), f.fps.end(), [&](const fps_patch& p) { return fps_patch_fits(p, now); });

			if (decide_update_hold(true, f.pin, f.fps, now, updates).held)
			{
				m.fps_note = version_reason::fps_held;
			}
			else if (version_value(now) >= 0.0 && !fits_now &&
				std::any_of(m.rows.begin(), m.rows.end(), [](const version_row& r) { return !r.fps_patch.empty() && r.enabled; }))
			{
				m.fps_note = version_reason::fps_past;
			}
		}

		return m;
	}

	// ---- the moves ----

	bool path_exists(const std::string& path)
	{
		return lexists(path);
	}

	bool is_dir(const std::string& path)
	{
		struct stat st{};
		return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
	}

	bool make_dirs(const std::string& dir_in)
	{
		std::string dir = dir_in;

		while (dir.size() > 1 && dir.back() == '/')
		{
			dir.pop_back();
		}

		if (dir.empty() || is_dir(dir))
		{
			return true;
		}

		const std::string parent = parent_of(dir);

		if (!parent.empty() && !make_dirs(parent))
		{
			return false;
		}

		return ::mkdir(dir.c_str(), 0777) == 0 || (errno == EEXIST && is_dir(dir));
	}

	bool read_text(const std::string& path, std::string& out)
	{
		out.clear();
		FILE* f = std::fopen(path.c_str(), "rb");

		if (!f)
		{
			return false;
		}

		char buf[4096];
		size_t n = 0;

		while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0)
		{
			out.append(buf, n);
		}

		const bool ok = !std::ferror(f);
		std::fclose(f);
		return ok;
	}

	bool write_text(const std::string& path, const std::string& text)
	{
		if (!make_dirs(parent_of(path)))
		{
			return false;
		}

		const std::string tmp = path + ".new";
		FILE* f = std::fopen(tmp.c_str(), "wb");

		if (!f)
		{
			return false;
		}

		const bool wrote = std::fwrite(text.data(), 1, text.size(), f) == text.size();
		const bool closed = std::fclose(f) == 0;

		if (!wrote || !closed || ::rename(tmp.c_str(), path.c_str()) != 0)
		{
			const int error = errno; // (why it failed, for the caller)
			::unlink(tmp.c_str());
			errno = error;
			return false;
		}

		return true;
	}

	std::vector<std::string> files_under(const std::string& dir, uint64_t* bytes)
	{
		std::vector<std::string> out;
		std::string d = dir;

		while (d.size() > 1 && d.back() == '/')
		{
			d.pop_back();
		}

		walk(d, {}, out, bytes);
		return out;
	}

	move_result move_listed(const std::string& from_dir, const std::vector<std::string>& files, const std::string& to_dir)
	{
		move_result r;
		const std::string from = with_slash(from_dir), to = with_slash(to_dir);
		std::vector<std::string> done;

		for (const std::string& rel : files)
		{
			struct stat st{};

			if (rel.empty() || !lexists(from + rel, &st) || S_ISDIR(st.st_mode))
			{
				continue;
			}

			int e = 0;

			if (lexists(to + rel))
			{
				e = EEXIST;
			}
			else if (!make_dirs(parent_of(to + rel)) || ::rename((from + rel).c_str(), (to + rel).c_str()) != 0)
			{
				e = errno ? errno : EIO;
			}

			if (e)
			{
				r.ok = false;
				r.error_path = from + rel;
				r.error_number = e;

				for (auto it = done.rbegin(); it != done.rend(); ++it)
				{
					::rename((to + *it).c_str(), (from + *it).c_str());
				}

				r.files = 0;
				return r;
			}

			done.push_back(rel);
			r.files++;
		}

		return r;
	}

	move_result move_tree(const std::string& from_dir, const std::string& to_dir, const std::string& displaced_dir)
	{
		move_result r;
		const std::string from = with_slash(from_dir), to = with_slash(to_dir), displaced = with_slash(displaced_dir);

		for (const std::string& rel : files_under(from_dir))
		{
			struct stat st{};

			if (lexists(to + rel, &st))
			{
				if (S_ISDIR(st.st_mode))
				{
					r.ok = false;
					r.error_path = to + rel;
					r.error_number = EISDIR;
					return r;
				}

				std::string aside = displaced + rel;

				for (int n = 1; lexists(aside); n++)
				{
					aside = displaced + rel + "." + std::to_string(n);
				}

				if (!make_dirs(parent_of(aside)) || ::rename((to + rel).c_str(), aside.c_str()) != 0)
				{
					r.ok = false;
					r.error_path = to + rel;
					r.error_number = errno ? errno : EIO;
					return r;
				}
			}

			if (!make_dirs(parent_of(to + rel)) || ::rename((from + rel).c_str(), (to + rel).c_str()) != 0)
			{
				r.ok = false;
				r.error_path = from + rel;
				r.error_number = errno ? errno : EIO;
				return r;
			}

			r.files++;
		}

		remove_empty_dirs(from_dir, true);
		return r;
	}

	move_result keep_originals(const std::string& game_dir, const std::vector<std::string>& package_files, const std::set<std::string>& update_files,
		const std::string& originals_dir, const std::set<std::string>& copy_names, std::vector<std::string>& kept)
	{
		move_result r;
		const std::string game = with_slash(game_dir), originals = with_slash(originals_dir);
		std::vector<std::pair<std::string, bool>> done; // (path, copied)

		for (const std::string& rel : package_files)
		{
			if (rel.empty() || update_files.contains(rel))
			{
				continue;
			}

			if (lexists(originals + rel))
			{
				kept.push_back(rel); // (kept by an install that did not end)
				continue;
			}

			struct stat st{};

			if (!lexists(game + rel, &st) || S_ISDIR(st.st_mode))
			{
				continue;
			}

			const size_t slash = rel.find_last_of('/');
			const std::string name = slash == std::string::npos ? rel : rel.substr(slash + 1);
			const bool copy = copy_names.contains(name);
			bool ok = make_dirs(parent_of(originals + rel));
			ok = ok && (copy ? copy_file(game + rel, originals + rel) : ::rename((game + rel).c_str(), (originals + rel).c_str()) == 0);

			if (!ok)
			{
				r.ok = false;
				r.error_path = game + rel;
				r.error_number = errno ? errno : EIO;

				for (auto it = done.rbegin(); it != done.rend(); ++it)
				{
					if (it->second)
					{
						::unlink((originals + it->first).c_str());
					}
					else
					{
						::rename((originals + it->first).c_str(), (game + it->first).c_str());
					}
				}

				return r;
			}

			done.emplace_back(rel, copy);
			kept.push_back(rel);
			r.files++;
		}

		return r;
	}

	move_result put_back_originals(const std::string& game_dir, const std::vector<std::string>& kept, const std::string& originals_dir)
	{
		move_result r;
		const std::string game = with_slash(game_dir), originals = with_slash(originals_dir);

		for (const std::string& rel : kept)
		{
			if (!lexists(originals + rel))
			{
				continue;
			}

			// (the original goes back over what the install left there: a file of the package, written in part)
			if (!make_dirs(parent_of(game + rel)) || ::rename((originals + rel).c_str(), (game + rel).c_str()) != 0)
			{
				r.ok = false;
				r.error_path = originals + rel;
				r.error_number = errno ? errno : EIO;
				continue;
			}

			r.files++;
		}

		remove_empty_dirs(originals_dir, true);
		return r;
	}

	bool keep_sfo(const std::string& sfo, const std::string& copy)
	{
		std::string text;
		return (read_text(sfo, text) || !path_exists(sfo)) && write_text(copy, text);
	}

	bool put_back_sfo(const std::string& sfo, const std::string& copy, bool& changed)
	{
		std::string before, now;
		changed = false;

		if (!read_text(copy, before))
		{
			return false;
		}

		read_text(sfo, now);
		changed = now != before;

		if (changed && !before.empty())
		{
			return ::rename(copy.c_str(), sfo.c_str()) == 0;
		}

		::unlink(copy.c_str());
		return !changed || ::unlink(sfo.c_str()) == 0;
	}

	void remove_empty_dirs(const std::string& dir_in, bool self)
	{
		std::string dir = dir_in;

		while (dir.size() > 1 && dir.back() == '/')
		{
			dir.pop_back();
		}

		// PS5SX3 TB18.1: only a folder that is no link, and only such folders in it (ps5_entry.h real_folder(); TB15.3's lstat() fails in the title on
		// the console: nothing was removed there).
		if (ps5::entry::real_folder(dir) != ps5::entry::folder_answer::folder)
		{
			return;
		}

		if (ps5::entry::name_list subs; ps5::entry::read_names(dir, subs))
		{
			for (const auto& [name, type] : subs)
			{
				if (ps5::entry::real_folder(dir + "/" + name, type) == ps5::entry::folder_answer::folder)
				{
					remove_empty_dirs(dir + "/" + name, true);
				}
			}
		}

		if (self)
		{
			::rmdir(dir.c_str()); // (fails, and nothing happens, while something is in it)
		}
	}
}
