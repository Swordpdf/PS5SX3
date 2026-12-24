// RPCS3-PS5 launcher ("the shelf"): the pictures of the games (see shelf_art.h).
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#include "shelf_art.h"
#include "shelf_icons.inc"

#include <algorithm>
#include <cmath>
#include <cstring>

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#include "stb_image.h"

#define STB_IMAGE_RESIZE_IMPLEMENTATION
#define STB_IMAGE_RESIZE_STATIC
#include "stb_image_resize2.h"

// PS5SX3 friends step 2: a profile's picture written as PNG (avatar_png), into memory only.
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_IMAGE_WRITE_STATIC
#define STBI_WRITE_NO_STDIO
#include "stb_image_write.h"

#include <fstream>
#include <iterator>

namespace shelf
{
	namespace
	{
		bool load_rgba(const std::string& path, std::vector<uint8_t>& px, int& w, int& h)
		{
			std::ifstream in(path, std::ios::binary);

			if (!in)
			{
				return false;
			}

			const std::vector<uint8_t> file((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
			int channels = 0;
			uint8_t* data = stbi_load_from_memory(file.data(), static_cast<int>(file.size()), &w, &h, &channels, 4);

			if (!data)
			{
				return false;
			}

			px.assign(data, data + static_cast<size_t>(w) * h * 4);
			stbi_image_free(data);
			return w > 0 && h > 0;
		}

		std::vector<uint8_t> resized(const std::vector<uint8_t>& src, int sw, int sh, int dw, int dh)
		{
			std::vector<uint8_t> dst(static_cast<size_t>(dw) * dh * 4);
			stbir_resize_uint8_srgb(src.data(), sw, sh, sw * 4, dst.data(), dw, dh, dw * 4, STBIR_RGBA);
			return dst;
		}

		// A gentle unsharp mask (after an enlargement, which softens).
		void sharpen(std::vector<uint8_t>& px, int w, int h, float amount)
		{
			const std::vector<uint8_t> src = px;

			for (int y = 1; y + 1 < h; y++)
			{
				for (int x = 1; x + 1 < w; x++)
				{
					for (int c = 0; c < 3; c++)
					{
						const auto at = [&](int xx, int yy) { return static_cast<int>(src[(static_cast<size_t>(yy) * w + xx) * 4 + c]); };
						const int centre = at(x, y);
						const int blur = (at(x - 1, y) + at(x + 1, y) + at(x, y - 1) + at(x, y + 1) + 4 * centre) / 8;
						px[(static_cast<size_t>(y) * w + x) * 4 + c] = static_cast<uint8_t>(std::clamp(static_cast<int>(centre + (centre - blur) * amount * 2.0f), 0, 255));
					}
				}
			}
		}

		// A box blur made of `passes` passes of a running sum, horizontal then vertical (three passes are close to a Gaussian).
		void box_blur(std::vector<uint8_t>& px, int w, int h, int radius, int passes)
		{
			std::vector<uint8_t> tmp(px.size());

			const auto run = [&](const std::vector<uint8_t>& in, std::vector<uint8_t>& out, bool horizontal)
			{
				const int lines = horizontal ? h : w;
				const int length = horizontal ? w : h;
				const int step = horizontal ? 4 : w * 4;
				const int line_step = horizontal ? w * 4 : 4;

				for (int line = 0; line < lines; line++)
				{
					const uint8_t* src = in.data() + static_cast<size_t>(line) * line_step;
					uint8_t* dst = out.data() + static_cast<size_t>(line) * line_step;

					for (int c = 0; c < 4; c++)
					{
						int sum = 0;

						for (int i = -radius; i <= radius; i++)
						{
							sum += src[static_cast<size_t>(std::clamp(i, 0, length - 1)) * step + c];
						}

						for (int i = 0; i < length; i++)
						{
							dst[static_cast<size_t>(i) * step + c] = static_cast<uint8_t>(sum / (2 * radius + 1));
							sum += src[static_cast<size_t>(std::min(i + radius + 1, length - 1)) * step + c];
							sum -= src[static_cast<size_t>(std::max(i - radius, 0)) * step + c];
						}
					}
				}
			};

			for (int p = 0; p < passes; p++)
			{
				run(px, tmp, true);
				run(tmp, px, false);
			}
		}

		color rgb_to_accent(const std::vector<uint8_t>& px, int w, int h)
		{
			double r = 0, g = 0, b = 0, weight = 0;
			const int step = std::max(1, std::min(w, h) / 48);
			int n = 0;

			for (int y = 0; y < h; y += step)
			{
				for (int x = 0; x < w; x += step)
				{
					const uint8_t* p = &px[(static_cast<size_t>(y) * w + x) * 4];

					if (p[3] < 128)
					{
						continue;
					}

					const double pr = p[0] / 255.0, pg = p[1] / 255.0, pb = p[2] / 255.0;
					const double mx = std::max({pr, pg, pb}), mn = std::min({pr, pg, pb});
					const double sat = mx > 0 ? (mx - mn) / mx : 0;
					const double wgt = sat * sat * mx * mx + 0.002;
					r += pr * wgt;
					g += pg * wgt;
					b += pb * wgt;
					weight += wgt;
					n++;
				}
			}

			if (!n)
			{
				return {0.35f, 0.45f, 0.95f, 1.0f};
			}

			double cr = r / weight, cg = g / weight, cb = b / weight;

			// The colour's hue with a saturation and value that suit glow: never grey, never dim.
			const double mx = std::max({cr, cg, cb}), mn = std::min({cr, cg, cb});
			double hue = 0;

			if (mx - mn > 1e-6)
			{
				if (mx == cr)
				{
					hue = std::fmod((cg - cb) / (mx - mn), 6.0);
				}
				else if (mx == cg)
				{
					hue = (cb - cr) / (mx - mn) + 2.0;
				}
				else
				{
					hue = (cr - cg) / (mx - mn) + 4.0;
				}

				hue /= 6.0;

				if (hue < 0)
				{
					hue += 1.0;
				}
			}

			const double sat = mx > 0 ? (mx - mn) / mx : 0;
			return from_hsv(static_cast<float>(hue), static_cast<float>(std::clamp(sat * 1.15, 0.45, 0.9)), static_cast<float>(std::clamp(mx * 1.1, 0.7, 1.0)));
		}

		uint32_t hash_string(const std::string& s)
		{
			uint32_t h = 2166136261u;

			for (const char c : s)
			{
				h = (h ^ static_cast<uint8_t>(c)) * 16777619u;
			}

			return h;
		}

		// A smooth two-colour gradient (a small picture: the sampler enlarges it) for a game without art.
		std::vector<uint8_t> gradient_rgba(int w, int h, const color& a, const color& b)
		{
			std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4);

			for (int y = 0; y < h; y++)
			{
				for (int x = 0; x < w; x++)
				{
					const float t = saturate((static_cast<float>(x) / (w - 1) * 0.55f + static_cast<float>(y) / (h - 1) * 0.75f) / 1.3f);
					const color c = mix(a, b, t);
					uint8_t* p = &px[(static_cast<size_t>(y) * w + x) * 4];
					p[0] = static_cast<uint8_t>(c.r * 255.0f + 0.5f);
					p[1] = static_cast<uint8_t>(c.g * 255.0f + 0.5f);
					p[2] = static_cast<uint8_t>(c.b * 255.0f + 0.5f);
					p[3] = 255;
				}
			}

			return px;
		}
	}

	// What the worker makes and the render thread takes.
	struct art_cache::slot
	{
		// The state of each half (the tile, the background): nothing wanted, queued or being made, made and waiting for the render thread, or a texture.
		enum class stage { idle, working, decoded, uploaded };
		stage icon_stage = stage::idle;
		stage bg_stage = stage::idle;

		std::vector<uint8_t> icon_px;
		int icon_w = 0, icon_h = 0;
		std::vector<uint8_t> bg_px, blur_px;
		int bg_w = 0, bg_h = 0, blur_w = 0, blur_h = 0;
		color icon_accent, bg_accent;
		bool icon_ok = false, bg_ok = false, bg_from_icon = false;
		uint64_t icon_generation = 0, bg_generation = 0;

		art_set art;
		texture* icon_tex = nullptr;
		texture* bg_tex = nullptr;
		texture* blur_tex = nullptr;
		bool placeholder_made = false;
		texture* placeholder_tex = nullptr;
	};

	art_cache::art_cache(renderer& r, bool threaded)
		: m_renderer(r), m_threaded(threaded), m_icons(r, threaded)
	{
		if (m_threaded)
		{
			// A system that would not make the thread gets its pictures made in update(), a couple a frame.
			m_threaded = m_thread.start([this] { worker(); });
		}
	}

	art_cache::~art_cache()
	{
		{
			std::lock_guard lock(m_mutex);
			m_stop = true;
		}

		m_cv.notify_all();

		m_thread.join();

		set_games(nullptr);

		if (m_ui_icons)
		{
			m_renderer.destroy_texture(m_ui_icons);
		}
	}

	const texture* art_cache::ui_icon(const char* name, rect& uv)
	{
		int index = -1;

		for (int i = 0; i < static_cast<int>(std::size(shelf_icons::names)); i++)
		{
			if (name && std::strcmp(name, shelf_icons::names[i]) == 0)
			{
				index = i;
				break;
			}
		}

		if (index < 0)
		{
			return nullptr;
		}

		if (!m_ui_icons_tried)
		{
			m_ui_icons_tried = true;
			int w = 0, h = 0, channels = 0;
			uint8_t* gray = stbi_load_from_memory(shelf_icons::png, static_cast<int>(sizeof(shelf_icons::png)), &w, &h, &channels, 1);

			if (gray && w == shelf_icons::cols * shelf_icons::cell && h == shelf_icons::rows * shelf_icons::cell)
			{
				std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4, 255);

				for (size_t i = 0; i < static_cast<size_t>(w) * h; i++)
				{
					px[i * 4 + 3] = gray[i];
				}

				m_ui_icons = m_renderer.create_texture(static_cast<uint32_t>(w), static_cast<uint32_t>(h), VK_FORMAT_R8G8B8A8_UNORM, px.data());
			}

			stbi_image_free(gray);
		}

		if (!m_ui_icons)
		{
			return nullptr;
		}

		const float cw = 1.0f / shelf_icons::cols, ch = 1.0f / shelf_icons::rows;
		uv = {static_cast<float>(index % shelf_icons::cols) * cw, static_cast<float>(index / shelf_icons::cols) * ch, cw, ch};
		return m_ui_icons;
	}

	void art_cache::set_games(const std::vector<game_entry>* games)
	{
		// Wait for the worker to finish what it is making (it works on the old slots).
		{
			std::unique_lock lock(m_mutex);
			m_jobs.clear();
			m_cv.wait(lock, [this] { return m_running == 0; });
			m_generation++;
		}

		for (auto& s : m_slots)
		{
			drop(*s, true, true);

			if (s->placeholder_tex)
			{
				m_renderer.destroy_texture(s->placeholder_tex);
			}
		}

		m_slots.clear();
		m_games = games;

		if (games)
		{
			for (size_t i = 0; i < games->size(); i++)
			{
				m_slots.push_back(std::make_unique<slot>());
			}
		}
	}

	void art_cache::drop(slot& s, bool icon, bool background)
	{
		if (icon)
		{
			if (s.icon_tex)
			{
				m_renderer.destroy_texture(s.icon_tex);
			}

			s.icon_tex = nullptr;
			s.icon_px.clear();
			s.icon_px.shrink_to_fit();
			s.icon_stage = slot::stage::idle;
			s.art.has_icon = false;
			s.art.icon_fade = 0.0f;
			s.art.icon = s.placeholder_tex;
			s.icon_ok = false;
		}

		if (background)
		{
			if (s.bg_tex)
			{
				m_renderer.destroy_texture(s.bg_tex);
			}

			if (s.blur_tex)
			{
				m_renderer.destroy_texture(s.blur_tex);
			}

			s.bg_tex = s.blur_tex = nullptr;
			s.bg_px.clear();
			s.bg_px.shrink_to_fit();
			s.blur_px.clear();
			s.blur_px.shrink_to_fit();
			s.bg_stage = slot::stage::idle;
			s.art.has_bg = false;
			s.art.bg_fade = 0.0f;
			s.art.bg_sharp = nullptr;
			s.art.bg_blur = s.placeholder_tex;
			s.bg_ok = false;
		}
	}

	void art_cache::request(int index, bool background)
	{
		if (index < 0 || index >= static_cast<int>(m_slots.size()))
		{
			return;
		}

		slot& s = *m_slots[static_cast<size_t>(index)];

		{
			std::lock_guard lock(m_mutex);
			slot::stage& stage = background ? s.bg_stage : s.icon_stage;

			if (stage != slot::stage::idle)
			{
				return;
			}

			stage = slot::stage::working;
			(background ? s.bg_generation : s.icon_generation) = m_generation;
			m_jobs.push_back({index, background});
		}

		if (m_threaded)
		{
			m_cv.notify_one();
		}
	}

	void art_cache::run_job(const job& j)
	{
		slot& s = *m_slots[static_cast<size_t>(j.index)];
		const game_entry& g = (*m_games)[static_cast<size_t>(j.index)];

		if (!j.background)
		{
			std::vector<uint8_t> px;
			int w = 0, h = 0;

			if (!g.icon_path.empty() && load_rgba(g.icon_path, px, w, h))
			{
				s.icon_accent = rgb_to_accent(px, w, h);

				// The tile is 320x176 in the games; it is drawn up to three times that at 4K, so it is enlarged with a good filter first.
				if (w < 640)
				{
					const int nw = w * 2, nh = h * 2;
					px = resized(px, w, h, nw, nh);
					sharpen(px, nw, nh, 0.3f);
					w = nw;
					h = nh;
				}

				s.icon_px = std::move(px);
				s.icon_w = w;
				s.icon_h = h;
				s.icon_ok = true;
			}
			else
			{
				s.icon_ok = false;
			}
		}
		else
		{
			std::vector<uint8_t> px;
			int w = 0, h = 0;
			bool from_icon = false;

			if (!g.pic_path.empty() && load_rgba(g.pic_path, px, w, h))
			{
				s.bg_ok = true;
			}
			else if (!g.icon_path.empty() && load_rgba(g.icon_path, px, w, h))
			{
				s.bg_ok = true;
				from_icon = true;
			}
			else
			{
				s.bg_ok = false;
			}

			if (s.bg_ok)
			{
				s.bg_accent = rgb_to_accent(px, w, h);
				s.bg_from_icon = from_icon;

				// The blurred copy: small, blurred a lot, enlarged by the sampler.
				const int bw = 480, bh = std::max(1, static_cast<int>(std::lround(480.0 * h / w)));
				std::vector<uint8_t> blur = resized(px, w, h, bw, bh);
				box_blur(blur, bw, bh, from_icon ? 10 : 7, 3);
				s.blur_px = std::move(blur);
				s.blur_w = bw;
				s.blur_h = bh;

				if (from_icon)
				{
					// No sharp background: the blurred one stands in for both.
					s.bg_px.clear();
					s.bg_w = 0;
					s.bg_h = 0;
				}
				else
				{
					s.bg_px = std::move(px);
					s.bg_w = w;
					s.bg_h = h;
				}
			}
		}
	}

	void art_cache::worker()
	{
		for (;;)
		{
			job j{};

			{
				std::unique_lock lock(m_mutex);
				m_cv.wait(lock, [this] { return m_stop || !m_jobs.empty(); });

				if (m_stop)
				{
					return;
				}

				// The job nearest to the selection first (a fast scroll leaves the ones it passed for later).
				size_t best = 0;
				int best_distance = 1 << 30;

				for (size_t i = 0; i < m_jobs.size(); i++)
				{
					const int d = distance_of(m_jobs[i].index) * 2 + (m_jobs[i].background ? 0 : 1);

					if (d < best_distance)
					{
						best_distance = d;
						best = i;
					}
				}

				j = m_jobs[best];
				m_jobs.erase(m_jobs.begin() + static_cast<std::ptrdiff_t>(best));
				m_running++;
			}

			run_job(j);

			{
				std::lock_guard lock(m_mutex);
				slot& s = *m_slots[static_cast<size_t>(j.index)];
				(j.background ? s.bg_stage : s.icon_stage) = slot::stage::decoded;
				m_running--;
			}

			m_cv.notify_all();
		}
	}

	texture* art_cache::make_placeholder(const std::string& key, color& accent)
	{
		const uint32_t h = hash_string(key);
		const float hue = static_cast<float>(h % 360) / 360.0f;
		accent = from_hsv(hue, 0.62f, 0.95f);
		const color a = from_hsv(hue, 0.55f, 0.55f);
		const color b = from_hsv(hue + 0.08f, 0.6f, 0.2f);
		const std::vector<uint8_t> px = gradient_rgba(32, 18, a, b);
		return m_renderer.create_texture(32, 18, VK_FORMAT_R8G8B8A8_UNORM, px.data());
	}

	void art_cache::upload(slot& s)
	{
		if (s.icon_stage == slot::stage::decoded)
		{
			if (s.icon_ok)
			{
				s.icon_tex = m_renderer.create_texture(static_cast<uint32_t>(s.icon_w), static_cast<uint32_t>(s.icon_h), VK_FORMAT_R8G8B8A8_UNORM, s.icon_px.data());
				s.art.icon = s.icon_tex ? s.icon_tex : s.art.icon;
				s.art.has_icon = s.icon_tex != nullptr;
				s.art.icon_fade = 0.0f;

				if (s.art.has_icon)
				{
					s.art.accent = s.icon_accent;
				}
			}

			s.icon_px.clear();
			s.icon_px.shrink_to_fit();
			s.icon_stage = slot::stage::uploaded;
		}

		if (s.bg_stage == slot::stage::decoded)
		{
			if (s.bg_ok)
			{
				if (!s.bg_px.empty())
				{
					s.bg_tex = m_renderer.create_texture(static_cast<uint32_t>(s.bg_w), static_cast<uint32_t>(s.bg_h), VK_FORMAT_R8G8B8A8_UNORM, s.bg_px.data());
				}

				s.blur_tex = m_renderer.create_texture(static_cast<uint32_t>(s.blur_w), static_cast<uint32_t>(s.blur_h), VK_FORMAT_R8G8B8A8_UNORM, s.blur_px.data());
				s.art.bg_sharp = s.bg_tex;
				s.art.bg_blur = s.blur_tex ? s.blur_tex : s.art.bg_blur;
				s.art.has_bg = s.blur_tex != nullptr;
				s.art.bg_fade = 0.0f;
				s.art.bg_aspect = s.bg_w ? static_cast<float>(s.bg_w) / s.bg_h : static_cast<float>(s.blur_w) / s.blur_h;

				if (s.art.has_bg && !s.art.has_icon)
				{
					s.art.accent = s.bg_accent;
				}
			}

			s.bg_px.clear();
			s.bg_px.shrink_to_fit();
			s.blur_px.clear();
			s.blur_px.shrink_to_fit();
			s.bg_stage = slot::stage::uploaded;
		}
	}

	int art_cache::distance_of(int index) const
	{
		return index >= 0 && index < static_cast<int>(m_distance.size()) ? m_distance[static_cast<size_t>(index)] : k_far;
	}

	void art_cache::update(float dt, const std::vector<int>& order, int center, const int pins[2])
	{
		m_icons.update(dt);

		if (!m_games)
		{
			return;
		}

		const int count = static_cast<int>(m_slots.size());
		const int shown = static_cast<int>(order.size());
		center = std::clamp(center, 0, std::max(0, shown - 1));

		// How far each game is from the selection, on the screen: the position in the order the interface shows them. (Games that are
		// not shown at all are far.)
		{
			std::lock_guard lock(m_mutex);
			m_distance.assign(static_cast<size_t>(count), k_far);

			for (int pos = 0; pos < shown; pos++)
			{
				const int game = order[static_cast<size_t>(pos)];

				if (game >= 0 && game < count)
				{
					m_distance[static_cast<size_t>(game)] = std::abs(pos - center);
				}
			}
		}

		const auto at = [&](int pos) { return pos >= 0 && pos < shown ? order[static_cast<size_t>(pos)] : -1; };

		// Ask for what will be drawn: the tiles ahead and behind, the background of the selection and of its neighbours.
		for (int pos = center - 3; pos <= center + 12; pos++)
		{
			request(at(pos), false);
		}

		for (const int pos : {center, center + 1, center - 1})
		{
			request(at(pos), true);
		}

		// Synchronous mode: make what was asked for now, nearest first.
		if (!m_threaded)
		{
			while (!m_jobs.empty())
			{
				size_t best = 0;
				int best_distance = 1 << 30;

				for (size_t i = 0; i < m_jobs.size(); i++)
				{
					const int d = distance_of(m_jobs[i].index) * 2 + (m_jobs[i].background ? 0 : 1);

					if (d < best_distance)
					{
						best_distance = d;
						best = i;
					}
				}

				const job j = m_jobs[best];
				m_jobs.erase(m_jobs.begin() + static_cast<std::ptrdiff_t>(best));
				run_job(j);
				slot& s = *m_slots[static_cast<size_t>(j.index)];
				(j.background ? s.bg_stage : s.icon_stage) = slot::stage::decoded;
			}
		}

		// The placeholders (cheap: made for the games near the selection when first wanted).
		for (int pos = center - 3; pos <= center + 12; pos++)
		{
			const int i = at(pos);

			if (i < 0)
			{
				continue;
			}

			slot& s = *m_slots[static_cast<size_t>(i)];

			if (!s.placeholder_made)
			{
				s.placeholder_made = true;
				s.placeholder_tex = make_placeholder((*m_games)[static_cast<size_t>(i)].key, s.art.accent);
				s.art.placeholder = s.placeholder_tex;

				if (!s.art.icon)
				{
					s.art.icon = s.placeholder_tex;
				}

				if (!s.art.bg_blur)
				{
					s.art.bg_blur = s.placeholder_tex;
				}
			}
		}

		// Turn what the worker finished into textures, the nearest games first, a couple a frame.
		{
			std::vector<int> ready;
			{
				std::lock_guard lock(m_mutex);

				for (int i = 0; i < count; i++)
				{
					const slot& s = *m_slots[static_cast<size_t>(i)];

					if (s.icon_stage == slot::stage::decoded || s.bg_stage == slot::stage::decoded)
					{
						ready.push_back(i);
					}
				}
			}

			std::sort(ready.begin(), ready.end(), [this](int a, int b) { return distance_of(a) < distance_of(b); });
			int budget = m_threaded ? 2 : 1 << 20;

			for (const int i : ready)
			{
				if (budget-- <= 0)
				{
					break;
				}

				upload(*m_slots[static_cast<size_t>(i)]);
			}
		}

		// The fades, and the far games let go.
		for (int i = 0; i < count; i++)
		{
			slot& s = *m_slots[static_cast<size_t>(i)];
			s.art.icon_fade = std::min(1.0f, s.art.icon_fade + dt * 4.0f);
			s.art.bg_fade = std::min(1.0f, s.art.bg_fade + dt * 3.0f);
			const int distance = distance_of(i);

			if (distance > 24 && s.icon_stage == slot::stage::uploaded)
			{
				drop(s, true, false);
			}

			if (distance > 3 && s.bg_stage == slot::stage::uploaded && i != pins[0] && i != pins[1])
			{
				drop(s, false, true);
			}
		}
	}

	const art_set& art_cache::get(int index)
	{
		static const art_set none;

		if (index < 0 || index >= static_cast<int>(m_slots.size()))
		{
			return none;
		}

		return m_slots[static_cast<size_t>(index)]->art;
	}

	bool art_cache::idle()
	{
		if (!m_icons.idle())
		{
			return false;
		}

		std::lock_guard lock(m_mutex);

		if (!m_jobs.empty() || m_running)
		{
			return false;
		}

		for (const auto& s : m_slots)
		{
			if (s->icon_stage == slot::stage::working || s->bg_stage == slot::stage::working || s->icon_stage == slot::stage::decoded || s->bg_stage == slot::stage::decoded)
			{
				return false;
			}
		}

		return true;
	}

	icon_cache::icon_cache(renderer& r, bool threaded)
		: m_renderer(r), m_threaded(threaded)
	{
	}

	icon_cache::~icon_cache()
	{
		{
			std::lock_guard lock(m_mutex);
			m_stop = true;
		}

		m_cv.notify_all();
		m_thread.join();

		for (auto& [path, e] : m_entries)
		{
			if (e.tex)
			{
				m_renderer.destroy_texture(e.tex);
			}
		}
	}

	icon_cache::result icon_cache::decode(const job& j)
	{
		result r;
		r.path = j.path;
		r.ok = load_rgba(j.path, r.px, r.w, r.h);

		if (r.ok && (r.w > j.max_side || r.h > j.max_side))
		{
			// Made smaller on the CPU with a good filter: the sampler has no mip chain, and a picture drawn at a third of its size
			// would shimmer.
			const double k = static_cast<double>(j.max_side) / std::max(r.w, r.h);
			const int w = std::max(1, static_cast<int>(std::lround(r.w * k)));
			const int h = std::max(1, static_cast<int>(std::lround(r.h * k)));
			r.px = resized(r.px, r.w, r.h, w, h);
			r.w = w;
			r.h = h;
		}

		if (!r.ok)
		{
			r.px.clear();
		}

		return r;
	}

	void icon_cache::worker()
	{
		for (;;)
		{
			job j;

			{
				std::unique_lock lock(m_mutex);
				m_cv.wait(lock, [this] { return m_stop || !m_jobs.empty(); });

				if (m_stop)
				{
					return;
				}

				// The latest request first: it is what the list shows now (a fast scroll leaves the rows it passed for later).
				j = std::move(m_jobs.back());
				m_jobs.pop_back();
				m_running++;
			}

			result r = decode(j);

			{
				std::lock_guard lock(m_mutex);
				m_results.push_back(std::move(r));
				m_running--;
			}
		}
	}

	const texture* icon_cache::get(const std::string& path, int max_side, float* fade)
	{
		if (fade)
		{
			*fade = 0.0f;
		}

		if (path.empty())
		{
			return nullptr;
		}

		const auto [it, added] = m_entries.try_emplace(path);
		entry& e = it->second;
		e.last_frame = m_frame;
		e.last_time = m_time;

		if (added)
		{
			if (m_threaded && !m_started)
			{
				// A system that would not make the thread gets its pictures made in update().
				m_started = true;
				m_threaded = m_thread.start([this] { worker(); });
			}

			{
				std::lock_guard lock(m_mutex);
				m_jobs.push_back({path, std::max(16, max_side)});
			}

			if (m_threaded)
			{
				m_cv.notify_one();
			}
		}

		if (e.tex && fade)
		{
			*fade = e.fade;
		}

		return e.tex;
	}

	void icon_cache::update(float dt)
	{
		m_frame++;
		m_time += dt;

		if (!m_threaded)
		{
			// Synchronous mode: make what was asked for now.
			std::deque<job> jobs;

			{
				std::lock_guard lock(m_mutex);
				jobs.swap(m_jobs);
			}

			for (const job& j : jobs)
			{
				m_ready.push_back(decode(j));
			}
		}
		else
		{
			std::lock_guard lock(m_mutex);

			while (!m_results.empty())
			{
				m_ready.push_back(std::move(m_results.front()));
				m_results.pop_front();
			}
		}

		// Textures for what is decoded, two a frame.
		int budget = m_threaded ? 2 : 1 << 20;

		while (!m_ready.empty() && budget > 0)
		{
			result r = std::move(m_ready.front());
			m_ready.pop_front();
			const auto it = m_entries.find(r.path);

			if (it == m_entries.end())
			{
				continue;
			}

			entry& e = it->second;

			if (r.ok)
			{
				e.tex = m_renderer.create_texture(static_cast<uint32_t>(r.w), static_cast<uint32_t>(r.h), VK_FORMAT_R8G8B8A8_UNORM, r.px.data());
				budget--;
			}

			e.ready = true;
			e.fade = 0.0f;
		}

		// The fades, and what is not wanted any more let go: what was not asked for in a while, then the least recently drawn beyond
		// k_keep (never what the last frame drew). An entry still being decoded stays: its result finds it.
		size_t textures = 0;

		for (auto it = m_entries.begin(); it != m_entries.end();)
		{
			entry& e = it->second;
			e.fade = std::min(1.0f, e.fade + dt * 4.0f);

			if (e.ready && m_time - e.last_time > k_forget_seconds)
			{
				if (e.tex)
				{
					m_renderer.destroy_texture(e.tex);
				}

				it = m_entries.erase(it);
				continue;
			}

			textures += e.tex ? 1 : 0;
			++it;
		}

		while (textures > k_keep)
		{
			auto oldest = m_entries.end();

			for (auto it = m_entries.begin(); it != m_entries.end(); ++it)
			{
				if (it->second.tex && it->second.last_frame + 1 < m_frame && (oldest == m_entries.end() || it->second.last_frame < oldest->second.last_frame))
				{
					oldest = it;
				}
			}

			if (oldest == m_entries.end())
			{
				break;
			}

			m_renderer.destroy_texture(oldest->second.tex);
			m_entries.erase(oldest);
			textures--;
		}
	}

	bool icon_cache::idle()
	{
		if (!m_ready.empty())
		{
			return false;
		}

		std::lock_guard lock(m_mutex);
		return m_jobs.empty() && m_results.empty() && m_running == 0;
	}

	std::vector<uint8_t> avatar_png(const std::vector<uint8_t>& file, int side, std::string& error)
	{
		int w = 0, h = 0, channels = 0;
		uint8_t* data = file.empty() ? nullptr : stbi_load_from_memory(file.data(), static_cast<int>(file.size()), &w, &h, &channels, 4);

		if (!data || w < 16 || h < 16 || side < 16 || side > 512)
		{
			if (data)
			{
				stbi_image_free(data);
			}

			error = data ? "the picture is too small" : "not a PNG or JPEG picture";
			return {};
		}

		// The middle square, then made `side` a side.
		const int s = std::min(w, h);
		const int x0 = (w - s) / 2, y0 = (h - s) / 2;
		std::vector<uint8_t> square(static_cast<size_t>(s) * s * 4);

		for (int y = 0; y < s; y++)
		{
			std::memcpy(&square[static_cast<size_t>(y) * s * 4], data + (static_cast<size_t>(y + y0) * w + x0) * 4, static_cast<size_t>(s) * 4);
		}

		stbi_image_free(data);
		std::vector<uint8_t> out_px(static_cast<size_t>(side) * side * 4);
		stbir_resize_uint8_srgb(square.data(), s, s, s * 4, out_px.data(), side, side, side * 4, STBIR_RGBA);

		std::vector<uint8_t> png;
		const auto sink = [](void* ctx, void* bytes, int n)
		{
			auto* v = static_cast<std::vector<uint8_t>*>(ctx);
			v->insert(v->end(), static_cast<uint8_t*>(bytes), static_cast<uint8_t*>(bytes) + n);
		};

		if (!stbi_write_png_to_func(sink, &png, side, side, 4, out_px.data(), side * 4) || png.empty())
		{
			error = "the picture could not be written";
			return {};
		}

		return png;
	}
}
