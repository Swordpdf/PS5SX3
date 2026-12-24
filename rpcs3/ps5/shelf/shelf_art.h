// RPCS3-PS5 launcher ("the shelf"): the pictures of the games. A game's ICON0 (the tile) and PIC1 (the background) are decoded
// on a worker thread, made ready there (the tile enlarged and sharpened, a blurred copy of the background, the accent colour of
// the art), and turned into textures on the render thread, a couple a frame. Only the games near the selection keep their
// pictures. The trophies' pictures (icon_cache) are made the same way, by file, while the trophy sheet asks for them.
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "shelf_library.h"
#include "shelf_math.h"
#include "shelf_render.h"
#include "shelf_thread.h"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace shelf
{
	// PS5SX3 friends step 2: a picture file's bytes (PNG or JPEG) cut square from its middle and made `side` pixels a side, as a PNG (a
	// profile's picture: ps5/platform/ps5_social.h). Empty with `error` (English) when it cannot be read.
	std::vector<uint8_t> avatar_png(const std::vector<uint8_t>& file, int side, std::string& error);

	// What the interface draws for one game.
	struct art_set
	{
		const texture* icon = nullptr;     // the tile; a plain gradient until the real one is ready
		const texture* bg_sharp = nullptr; // the background, or null when the game has none
		const texture* bg_blur = nullptr;  // a blurred background (made from the tile when there is no PIC1); a gradient until ready
		float bg_aspect = 16.0f / 9.0f;
		color accent{0.35f, 0.45f, 0.95f, 1.0f};
		bool has_icon = false;             // the tile is the game's own picture
		bool has_bg = false;
		float icon_fade = 0.0f;            // 0 to 1: how far the real tile has faded in over the placeholder
		float bg_fade = 0.0f;
		const texture* placeholder = nullptr;
	};

	// The small pictures of the trophies (TROP<id>.PNG, a set's ICON0.PNG), by file (2026-10-07, AI-assisted). Each is decoded on a
	// worker thread (in update() for the preview tool), made at most `max_side` pixels a side with its alpha kept, and turned into a
	// texture on the render thread, two a frame. What has not been asked for in a while is let go, and the least recently drawn
	// beyond k_keep of them, so a long list scrolled through holds only what is near.
	class icon_cache
	{
	public:
		// `threaded`: decode on a worker thread (started with the first picture asked for), or in update().
		icon_cache(renderer& r, bool threaded);
		~icon_cache();

		icon_cache(const icon_cache&) = delete;
		icon_cache& operator=(const icon_cache&) = delete;

		// The picture of the file at `path`: null until it is ready, and for a file that cannot be read. Asking for it keeps it. The
		// first request decides its size: a trophy's 240x240 drawn at 76 dp is 152 pixels at 2160p, so 176 keeps it sharp. `fade`,
		// when given, goes from 0 to 1 over the moments after the picture became ready (for a fade-in over a placeholder).
		const texture* get(const std::string& path, int max_side = 176, float* fade = nullptr);

		// Once a frame on the render thread: what the worker finished becomes textures; what is not wanted any more is let go.
		void update(float dt);

		// True when every picture asked for is ready (or known not to be readable).
		bool idle();

	private:
		struct entry
		{
			bool ready = false;      // decoded and made a texture, or known not to be readable (no texture)
			texture* tex = nullptr;
			float fade = 0.0f;
			uint64_t last_frame = 0; // the frame and the time it was last asked for
			float last_time = 0.0f;
		};

		struct job
		{
			std::string path;
			int max_side = 0;
		};

		struct result
		{
			std::string path;
			std::vector<uint8_t> px;
			int w = 0, h = 0;
			bool ok = false;
		};

		static result decode(const job& j);
		void worker();

		static constexpr size_t k_keep = 96;             // textures kept at most
		static constexpr float k_forget_seconds = 20.0f; // and none that was not asked for in this long

		renderer& m_renderer;
		std::unordered_map<std::string, entry> m_entries; // the render thread's own
		std::deque<result> m_ready;                       // decoded, waiting for their texture (the render thread's own)
		uint64_t m_frame = 0;
		float m_time = 0.0f;

		bool m_threaded;
		bool m_started = false;
		worker_thread m_thread;
		std::mutex m_mutex;
		std::condition_variable m_cv;
		std::deque<job> m_jobs;       // shared with the worker
		std::deque<result> m_results; // shared with the worker
		int m_running = 0;
		bool m_stop = false;
	};

	class art_cache
	{
	public:
		// `threaded`: decode on a worker thread (the console), or in update() (the preview tool, which wants every frame the same).
		art_cache(renderer& r, bool threaded);
		~art_cache();

		art_cache(const art_cache&) = delete;
		art_cache& operator=(const art_cache&) = delete;

		// The games, in the order the interface asks for them by index; they must outlive their use here. Drops everything held.
		void set_games(const std::vector<game_entry>* games);

		// Once a frame: asks for the pictures around the selection, turns what the worker finished into textures, lets go of the far
		// ones (except the backgrounds of the two games in `pins`, which the interface is still drawing). `order` is the games (as
		// indices) in the order the interface shows them and `center` the position of the selection in it: what is near is near on
		// the screen, whatever the order of the library.
		void update(float dt, const std::vector<int>& order, int center, const int pins[2]);

		const art_set& get(int index);

		// True when every requested picture is ready (the preview tool waits for that before it takes a frame), the trophies' too.
		bool idle();

		// The trophies' pictures. They live as long as the art and are kept going by update(); the interface asks for them by file.
		icon_cache& icons() { return m_icons; }

		// TB19.8: the UI icons by sl1kz (shelf_icons.inc), one texture made the first time they are asked for: white, the icon in the alpha.
		// `name` (the icon's file name without .svg) gives its place in it (`uv`); null when there is no such icon or no texture.
		const texture* ui_icon(const char* name, rect& uv);

	private:
		struct slot;
		struct job
		{
			int index;
			bool background;
		};

		void request(int index, bool background);
		int distance_of(int index) const;
		void run_job(const job& j);
		void worker();
		void upload(slot& s);
		void drop(slot& s, bool icon, bool background);
		texture* make_placeholder(const std::string& key, color& accent);

		renderer& m_renderer;
		const std::vector<game_entry>* m_games = nullptr;
		std::vector<std::unique_ptr<slot>> m_slots;
		std::vector<texture*> m_placeholders;

		bool m_threaded;
		worker_thread m_thread;
		std::mutex m_mutex;
		std::condition_variable m_cv;
		std::deque<job> m_jobs;
		bool m_stop = false;
		static constexpr int k_far = 1 << 20;
		std::vector<int> m_distance; // for each game: how far (in tiles) it is from the selection
		uint64_t m_generation = 0;
		int m_running = 0;
		icon_cache m_icons;
		texture* m_ui_icons = nullptr; // TB19.8 (ui_icon)
		bool m_ui_icons_tried = false;
	};
}
