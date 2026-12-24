#pragma once

// PS5SX3 TB18.4: the camera of the "Fake" camera setting ("Input/Output: Camera: Fake") on the PS5 (ps5_callbacks.cpp, get_camera_handler).
// The PS5 has no PlayStation Eye for a PS3 game: its system turns away a PS3 Eye plugged into its USB ports ("device not compatible", a
// TB18 tester with EyePet, 2026-10-27), and RPCS3's Qt and SDL cameras are desktop ones. Upstream's Fake camera is its null camera: a camera
// that is there, opens and streams, but whose frames hold nothing (cellCameraRead gives the game 0 bytes read, width and height 0). This one
// gives each frame a plain mid-grey picture of the game's size and format (ps5_camera_frame.h), with its width and height and counted frame
// numbers: to the game, a camera that works and sees an empty grey room. The games that cannot go on without a camera (EyePet, EyeCreate)
// get the setting from the title (rpcs3/ps5/title/game_configs); the setting's default, Null, is no camera, as before.

#include "Emu/Io/camera_handler_base.h"
#include "ps5/platform/ps5_camera_frame.h"

class ps5_plain_camera_handler final : public camera_handler_base
{
public:
	ps5_plain_camera_handler() : camera_handler_base() {}

	void open_camera() override { set_state(camera_handler_state::open); }
	void close_camera() override { set_state(camera_handler_state::closed); }
	void start_camera() override { set_state(camera_handler_state::running); }
	void stop_camera() override { set_state(camera_handler_state::open); }

	void set_format(s32 format, u32 bytesize) override
	{
		m_format = format;
		m_bytesize = bytesize;
	}

	void set_frame_rate(u32 frame_rate) override
	{
		m_frame_rate = frame_rate;
	}

	void set_resolution(u32 width, u32 height) override
	{
		m_width = width;
		m_height = height;
	}

	void set_mirrored(bool mirrored) override
	{
		m_mirrored = mirrored;
	}

	u64 frame_number() const override
	{
		return m_frames.load();
	}

	// A picture only while the camera runs (cellCamera asks for frames while it streams); the state goes back as the null camera's does.
	camera_handler_state get_image(u8* buf, u64 size, u32& width, u32& height, u64& frame_number, u64& bytes_read) override
	{
		const camera_handler_state state = get_state();
		width = 0;
		height = 0;
		frame_number = m_frames.load();
		bytes_read = 0;

		if (state == camera_handler_state::running)
		{
			bytes_read = ps5::camera::fill_plain_frame(buf, size, m_format);

			if (bytes_read)
			{
				width = m_width;
				height = m_height;
				frame_number = ++m_frames;
			}
		}

		return state;
	}

private:
	atomic_t<u64> m_frames = 0;
};
