#pragma once

// PS5SX3's port (AI-assisted, 2026-11-15): Snapdragon(TM) Game Super Resolution 1 (SGSR 1) as a Vulkan output scaling pass, next to
// RPCS3's FSR 1. SGSR (https://github.com/SnapdragonStudios/snapdragon-gsr) is BSD-3-Clause licensed; the shader in this folder keeps
// Qualcomm's copyright header and the license text.

#include "../../vkutils/sampler.h"
#include "../../VKCompute.h"

#include "../upscaling.h"

namespace vk
{
	namespace SGSR
	{
		// sgsr1_shader_mobile (RGBA mode, 12-tap Lanczos-like filter + edge sharpening) in one compute pass
		class sgsr1_pass : public compute_task
		{
			std::unique_ptr<vk::sampler> m_sampler;
			const vk::image_view* m_input_image = nullptr;
			const vk::image_view* m_output_image = nullptr;
			std::array<f32, 12> m_constants_buf {};  // ViewportInfo, OutputInfo, SgsrParams (3 x vec4)

			std::vector<glsl::program_input> get_inputs() override;
			void bind_resources(const vk::command_buffer&) override;

		public:
			sgsr1_pass();
			void run(const vk::command_buffer& cmd, vk::viewable_image* src, vk::viewable_image* dst, const size2u& input_size, const size2u& output_size);
		};
	}

	class sgsr_upscale_pass : public upscaler
	{
		std::unique_ptr<vk::viewable_image> m_output_left;
		std::unique_ptr<vk::viewable_image> m_output_right;

		void dispose_images();
		void initialize_image(u32 output_w, u32 output_h, rsx::flags32_t mode);

	public:
		vk::viewable_image* scale_output(
			const vk::command_buffer& cmd,          // CB
			vk::viewable_image* src,                // Source input
			VkImage present_surface,                // Present target. May be VK_NULL_HANDLE for some passes
			VkImageLayout present_surface_layout,   // Present surface layout, or VK_IMAGE_LAYOUT_UNDEFINED if no present target is provided
			const VkImageBlit& request,             // Scaling request information
			rsx::flags32_t mode                     // Mode
		) override;
	};
}
