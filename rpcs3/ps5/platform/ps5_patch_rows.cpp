// RPCS3-PS5: the list of patches that are on by default (see ps5_patch_rows.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5_patch_rows.h"

#include "util/endian.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>

namespace ps5::patchdefaults
{
	namespace
	{
		std::string_view trim_cr(std::string_view line)
		{
			while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
			{
				line.remove_suffix(1);
			}

			return line;
		}

		// The header lines: "# profile recommended; patch database game_patches/patch.yml: Version 1.2, sha256 <64 hex>; rows 2588; ...".
		void read_header(std::string_view line, list& out)
		{
			const auto after = [&line](std::string_view key) -> std::string_view
			{
				const size_t at = line.find(key);

				if (at == std::string_view::npos)
				{
					return {};
				}

				std::string_view rest = line.substr(at + key.size());
				return rest.substr(0, rest.find_first_of(" ;,\r"));
			};

			if (const std::string_view sha = after("sha256 "); sha.size() == 64 && out.database.empty())
			{
				out.database = std::string(sha);
			}

			if (const std::string_view profile = after("# profile "); !profile.empty() && out.profile.empty())
			{
				out.profile = std::string(profile);
			}

			if (const std::string_view count = after("; rows "); !count.empty() && out.declared == 0)
			{
				for (const char c : count)
				{
					if (c < '0' || c > '9')
					{
						return;
					}

					out.declared = out.declared * 10 + static_cast<size_t>(c - '0');
				}
			}
		}
	}

	bool parse_pairing(std::string_view text, std::vector<setting>& out)
	{
		out.clear();

		if (text.empty())
		{
			return false;
		}

		while (!text.empty())
		{
			const size_t semicolon = text.find(';');
			const std::string_view part = text.substr(0, semicolon);
			text = semicolon == std::string_view::npos ? std::string_view{} : text.substr(semicolon + 1);

			const size_t slash = part.find('/');
			const size_t equals = part.find('=');

			if (slash == std::string_view::npos || equals == std::string_view::npos || slash == 0 || equals < slash + 2 || equals + 1 >= part.size())
			{
				out.clear();
				return false;
			}

			out.push_back({std::string(part.substr(0, slash)), std::string(part.substr(slash + 1, equals - slash - 1)), std::string(part.substr(equals + 1))});
		}

		return !out.empty();
	}

	list parse(std::string_view text, std::string_view only_serial)
	{
		list out;

		while (!text.empty())
		{
			const size_t end = text.find('\n');
			const std::string_view line = trim_cr(text.substr(0, end));
			text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);

			if (line.empty())
			{
				continue;
			}

			if (line[0] == '#')
			{
				read_header(line, out);
				continue;
			}

			// hash TAB patch TAB title TAB serial TAB version TAB kind [TAB pairing [TAB required]]
			std::string_view fields[8];
			size_t n = 0;
			std::string_view rest = line;

			while (n < 7)
			{
				const size_t tab = rest.find('\t');

				if (tab == std::string_view::npos)
				{
					break;
				}

				fields[n++] = rest.substr(0, tab);
				rest = rest.substr(tab + 1);
			}

			// What is left is the last field: the kind (six fields), the pairing after the kind (seven) or the required mark after the pairing (eight).
			if (n < 5 || rest.empty() || rest.find('\t') != std::string_view::npos)
			{
				out.bad++;
				continue;
			}

			fields[n] = rest;
			const size_t count = n + 1;

			if (std::any_of(fields, fields + count, [](std::string_view f) { return f.empty(); }))
			{
				out.bad++;
				continue;
			}

			row r{std::string(fields[0]), std::string(fields[1]), std::string(fields[2]), std::string(fields[3]), std::string(fields[4]), std::string(fields[5]), {}, false};

			if (count >= 7 && fields[6] != "-" && !parse_pairing(fields[6], r.pairing))
			{
				out.bad++;
				continue;
			}

			// A required frame-rate patch would run without its settings when the recommended patches are off (only the required rows go in then).
			if (count == 8 && (fields[7] == "required" ? r.frame_rate() : fields[7] != "-"))
			{
				out.bad++;
				continue;
			}

			r.required = count == 8 && fields[7] == "required";

			out.total++;

			if (!only_serial.empty() && r.serial != only_serial && r.serial != "All")
			{
				continue;
			}

			out.rows.push_back(std::move(r));
		}

		return out;
	}

	void merge_own(std::vector<row>& rows, const std::vector<row>& own)
	{
		for (const row& o : own)
		{
			const auto same = std::find_if(rows.begin(), rows.end(), [&o](const row& r)
			{
				return r.hash == o.hash && r.name == o.name && r.title == o.title && r.serial == o.serial && r.version == o.version;
			});

			if (same == rows.end())
			{
				rows.push_back(o);
			}
			else
			{
				same->required = same->required || o.required;
			}
		}
	}

	bool compatible(const row& r, const chosen_settings& chosen)
	{
		for (const setting& s : r.pairing)
		{
			const auto it = chosen.find(s.path());

			if (it != chosen.end() && it->second != s.value)
			{
				return false;
			}
		}

		return true;
	}

	std::vector<row> usable_rows(const std::vector<row>& rows, bool frame_rate)
	{
		std::vector<row> out;

		for (const row& r : rows)
		{
			if (frame_rate || !r.frame_rate())
			{
				out.push_back(r);
			}
		}

		return out;
	}

	std::vector<row> pairable_rows(const std::vector<row>& usable)
	{
		std::vector<row> out;

		for (const row& r : usable)
		{
			if (r.frame_rate() && !r.pairing.empty())
			{
				out.push_back(r);
			}
		}

		return out;
	}

	std::vector<row> required_rows(const std::vector<row>& rows)
	{
		std::vector<row> out;

		for (const row& r : rows)
		{
			if (r.required)
			{
				out.push_back(r);
			}
		}

		return out;
	}

	std::vector<row> plan_rows(const std::vector<row>& rows, bool on, bool frame_rate, bool required)
	{
		if (on)
		{
			return usable_rows(rows, frame_rate); // (the required rows among them: none is a frame-rate row)
		}

		return required ? required_rows(rows) : std::vector<row>{};
	}

	std::vector<std::string> required_versions(const std::vector<row>& rows, std::string_view serial)
	{
		std::set<std::string> versions;

		for (const row& r : rows)
		{
			if (r.required && r.serial == serial)
			{
				versions.insert(r.version);
			}
		}

		return std::vector<std::string>(versions.begin(), versions.end());
	}

	std::vector<std::string> missing_required(const std::vector<row>& rows, std::string_view serial, std::string_view version, size_t required_applied,
		size_t spu_images)
	{
		if (required_applied || !spu_images || serial.empty() || version.empty())
		{
			return {};
		}

		std::vector<std::string> versions = required_versions(rows, serial);

		if (std::find(versions.begin(), versions.end(), version) != versions.end() || std::find(versions.begin(), versions.end(), "All") != versions.end())
		{
			return {};
		}

		return versions;
	}

	version_note old_version_note(std::string_view title, std::string_view version, const std::vector<std::string>& versions)
	{
		if (version.empty() || versions.empty() || std::find(versions.begin(), versions.end(), version) != versions.end() ||
			std::find(versions.begin(), versions.end(), "All") != versions.end())
		{
			return {};
		}

		const auto value = [](std::string_view v) { return std::strtod(std::string(v).c_str(), nullptr); };
		std::string latest, list;

		for (const std::string& v : versions)
		{
			list += (list.empty() ? "" : ", ") + v;

			if (latest.empty() || value(v) > value(latest))
			{
				latest = v;
			}
		}

		const std::string name = std::string(title.empty() ? std::string_view("The game") : title) + " " + std::string(version);
		version_note note;

		if (value(latest) > value(version))
		{
			note.message = name + ": update it to " + latest;
			note.sub_message = "PS5SX3's main fixes for the game are for " + list + ": this version may hang or crash after a while. "
				"Update it on the shelf: Triangle > Game version.";
		}
		else
		{
			note.message = name + ": no fixes for this version";
			note.sub_message = "PS5SX3's fixes for the game are for " + list + ": this version may hang or crash. Triangle > Game version on the shelf "
				"can switch it to " + latest + ".";
		}

		return note;
	}

	size_t fill(patch_engine::patch_map& config_map, const std::vector<row>& rows, const chosen_settings& chosen, std::vector<const row*>* left_out)
	{
		size_t put = 0;

		for (const row& r : rows)
		{
			if (!compatible(r, chosen))
			{
				if (left_out)
				{
					left_out->push_back(&r);
				}

				continue;
			}

			config_map[r.hash].patch_info_map[r.name].titles[r.title][r.serial][r.version].enabled = true;
			put++;
		}

		return put;
	}

	const row* find_row(const std::vector<row>& rows, std::string_view hash, std::string_view name, std::string_view serial, std::string_view version)
	{
		const row* best = nullptr;
		int best_rank = -1;

		for (const row& r : rows)
		{
			if (r.hash != hash || r.name != name)
			{
				continue;
			}

			const bool serial_ok = r.serial == serial || r.serial == "All";
			const bool version_ok = r.version == version || r.version == "All";

			if (!serial_ok || !version_ok)
			{
				continue;
			}

			const int rank = (r.serial == serial ? 2 : 0) + (r.version == version ? 1 : 0);

			if (rank > best_rank)
			{
				best = &r;
				best_rank = rank;
			}
		}

		return best;
	}

	bool in_memory(const patch_engine::patch_info& patch, const std::function<const u8*(u32 address, u32 size)>& at)
	{
		bool found = false;
		u64 own_code = 0;

		for (const patch_engine::patch_data& p : patch.data_list)
		{
			if (own_code)
			{
				own_code--; // (an instruction of the calloc above)
				continue;
			}

			if (patch.default_config_values.contains(p.original_value))
			{
				continue; // (a value the person sets: any may be there)
			}

			u8 want[8]{};
			u32 size = 0;

			const auto writes = [&want, &size](const auto& value)
			{
				size = sizeof(value);
				std::memcpy(want, &value, sizeof(value));
			};

			switch (p.type)
			{
			case patch_type::alloc: continue; // (memory of its own, which a savestate has too)
			case patch_type::code_alloc: own_code = p.value.long_value; continue;
			case patch_type::jump:
			case patch_type::jump_link:
			case patch_type::jump_func: continue;
			case patch_type::byte: writes(static_cast<u8>(p.value.long_value)); break;
			case patch_type::le16: writes(le_t<u16>(static_cast<u16>(p.value.long_value))); break;
			case patch_type::le32: writes(le_t<u32>(static_cast<u32>(p.value.long_value))); break;
			case patch_type::le64: writes(le_t<u64>(p.value.long_value)); break;
			case patch_type::lef32: writes(le_t<f32>(static_cast<f32>(p.value.double_value))); break;
			case patch_type::lef64: writes(le_t<f64>(p.value.double_value)); break;
			case patch_type::be16: writes(be_t<u16>(static_cast<u16>(p.value.long_value))); break;
			case patch_type::be32:
			case patch_type::bd32: writes(be_t<u32>(static_cast<u32>(p.value.long_value))); break;
			case patch_type::be64:
			case patch_type::bd64: writes(be_t<u64>(p.value.long_value)); break;
			case patch_type::bef32: writes(be_t<f32>(static_cast<f32>(p.value.double_value))); break;
			case patch_type::bef64: writes(be_t<f64>(p.value.double_value)); break;
			default: return false;
			}

			if (const u8* const has = at(p.offset, size))
			{
				if (std::memcmp(has, want, size) != 0)
				{
					return false;
				}

				found = true;
			}
		}

		return found;
	}

	std::vector<std::string> code_lines(const patch_engine::patch_info& patch, const std::function<const u8*(u32 address, u32 size)>& at, std::vector<u32>& said)
	{
		std::vector<std::string> lines;

		for (const patch_engine::patch_data& p : patch.data_list)
		{
			if (lines.size() >= 4 || said.size() >= 16)
			{
				break;
			}

			const u32 place = p.offset & ~3u;
			const auto near_place = [place](u32 other) { return std::max(place, other) - std::min(place, other) < 9 * 4; };

			if (p.type == patch_type::alloc || !at(place, 4) || std::any_of(said.begin(), said.end(), near_place))
			{
				continue;
			}

			said.push_back(place);

			char text[16];
			std::snprintf(text, sizeof(text), "0x%08x:", p.offset);
			std::string line = text;

			for (u32 i = 0; i < 25; i++)
			{
				// (no word: before the program's start or after its end)
				if (const u8* const word = at(place + i * 4 - 12 * 4, 4))
				{
					std::snprintf(text, sizeof(text), i == 12 ? " [%02x%02x%02x%02x]" : " %02x%02x%02x%02x", word[0], word[1], word[2], word[3]);
					line += text;
				}
			}

			lines.push_back(std::move(line));
		}

		return lines;
	}

	const row* borrow_row(const std::vector<row>& rows, std::string_view hash, std::string_view name, std::string_view version, const chosen_settings& chosen)
	{
		std::vector<const row*> found, same_version;

		for (const row& r : rows)
		{
			if (r.frame_rate() && r.hash == hash && r.name == name && r.serial != "All")
			{
				found.push_back(&r);

				if (r.version == version)
				{
					same_version.push_back(&r);
				}
			}
		}

		const std::vector<const row*>& pick = same_version.empty() ? found : same_version;

		if (pick.empty())
		{
			return nullptr;
		}

		const auto same_settings = [](const row& a, const row& b)
		{
			if (a.pairing.size() != b.pairing.size())
			{
				return false;
			}

			for (size_t i = 0; i < a.pairing.size(); i++)
			{
				if (a.pairing[i].path() != b.pairing[i].path() || a.pairing[i].value != b.pairing[i].value)
				{
					return false;
				}
			}

			return true;
		};

		for (const row* r : pick)
		{
			if (!same_settings(*r, *pick[0]))
			{
				return nullptr;
			}
		}

		return compatible(*pick[0], chosen) ? pick[0] : nullptr;
	}

	summary summarize(const std::vector<row>& rows, std::string_view serial)
	{
		summary out;
		std::set<std::string> names, fps_names, versions;

		for (const row& r : rows)
		{
			if (r.serial != serial)
			{
				continue;
			}

			out.rows++;

			if (r.frame_rate())
			{
				if (fps_names.insert(r.name).second)
				{
					out.fps_names.push_back(r.name);
				}
			}
			else if (names.insert(r.name).second)
			{
				out.names.push_back(r.name);
			}

			versions.insert(r.version);
		}

		out.versions.assign(versions.begin(), versions.end());
		return out;
	}

	std::vector<frame_rate_fit> frame_rate_fits(const std::vector<row>& rows, std::string_view serial, const chosen_settings& chosen)
	{
		std::vector<frame_rate_fit> out;
		std::map<std::string, std::set<std::string>> versions;

		for (const row& r : rows)
		{
			if (!r.frame_rate() || r.serial != serial || !compatible(r, chosen))
			{
				continue;
			}

			if (!versions.contains(r.name))
			{
				out.push_back({r.name, {}});
			}

			versions[r.name].insert(r.version);
		}

		for (frame_rate_fit& f : out)
		{
			const std::set<std::string>& v = versions[f.name];
			f.versions.assign(v.begin(), v.end());
		}

		return out;
	}

	std::string short_sha(const std::string& sha256)
	{
		return sha256.substr(0, 8);
	}

	std::string describe_change(const std::vector<setting>& pairing, const std::map<std::string, std::string>& old_values)
	{
		std::string text;

		for (const setting& s : pairing)
		{
			const auto it = old_values.find(s.path());
			const std::string old = it == old_values.end() ? "?" : it->second;
			text += (text.empty() ? "" : "; ") + s.key + " " + (old == s.value ? s.value + " (as before)" : old + " -> " + s.value);
		}

		return text;
	}
}
