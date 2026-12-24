#pragma once

#include "overlays.h"
#include "Emu/Cell/Modules/sceNpTrophy.h"

namespace rsx
{
	namespace overlays
	{
		struct trophy_notification : public user_interface
		{
		private:
			overlay_element frame;
			image_view image;
			label text_view;

			u64 display_sched_id = 0;
			u64 creation_time_us = 0;
			std::unique_ptr<image_info> icon_info;

			animation_translate sliding_animation;
			animation_color_interpolate fade_animation;

		public:
			trophy_notification();

			void update(u64 timestamp_us) override;

			compiled_resource get_compiled() override;

			s32 show(const SceNpTrophyDetails& trophy, const std::vector<uchar>& trophy_icon_buffer);

#ifdef RPCS3_PLATFORM_PS5
			// RPCS3-PS5: the pop-ups take turns through a queue that lives as long as the process, and the PS5 title runs one game
			// after another in one process: a pop-up destroyed before its turn ended (its game was left right after an unlock) would
			// hold the queue for every later game. ps5/platform/ps5_trophies.cpp starts a new queue when a game starts.
			static void reset_queue();
#endif
		};
	}
}
