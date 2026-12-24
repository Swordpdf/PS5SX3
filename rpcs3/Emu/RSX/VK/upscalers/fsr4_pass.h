#pragma once

#include "bilinear_pass.hpp"

#include <memory>

struct ps5fsr4_context;

namespace vk
{
	// Native PS5 FSR 4 integration. RPCS3's generic presentation path does not
	// expose per-game motion vectors, depth or camera jitter, so this pass uses
	// neutral auxiliary inputs and resets history every frame. It is therefore a
	// stable reconstruction/sharpening path, not full temporal game integration.
	class fsr4_upscale_pass final : public upscaler
	{
		std::unique_ptr<vk::viewable_image> m_color;
		std::unique_ptr<vk::viewable_image> m_depth;
		std::unique_ptr<vk::viewable_image> m_motion;
		std::unique_ptr<vk::viewable_image> m_output;
		ps5fsr4_context* m_context = nullptr;
		bilinear_upscale_pass m_fallback;
		u32 m_input_width = 0;
		u32 m_input_height = 0;
		u32 m_output_width = 0;
		u32 m_output_height = 0;
		bool m_failed = false;
		bool m_reported = false;

		void destroy_context();
		bool initialize(u32 input_width, u32 input_height, u32 output_width, u32 output_height);

	public:
		~fsr4_upscale_pass() override;

		vk::viewable_image* scale_output(
			const vk::command_buffer& cmd,
			vk::viewable_image* src,
			VkImage present_surface,
			VkImageLayout present_surface_layout,
			const VkImageBlit& request,
			rsx::flags32_t mode) override;
	};
}
