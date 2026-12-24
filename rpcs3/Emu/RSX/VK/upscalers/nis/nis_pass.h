#pragma once

// PS5SX3's port (AI-assisted, 2026-11-15): NVIDIA Image Scaling (NIS) v1.0.3 as a Vulkan output scaling pass, next to RPCS3's FSR 1.
// NIS (https://github.com/NVIDIAGameWorks/NVIDIAImageScaling) is MIT licensed; its files in this folder keep their license headers.

#include "../../vkutils/sampler.h"
#include "../../VKCompute.h"

#include "../upscaling.h"

namespace vk
{
	namespace NIS
	{
		// NVScaler (NIS_SCALER=1): one compute pass, 6-tap directional scaling + adaptive sharpening
		class scaler_pass : public compute_task
		{
			std::unique_ptr<vk::sampler> m_sampler;           // Linear clamp, the input picture
			std::unique_ptr<vk::sampler> m_coef_sampler;      // Nearest clamp, the coefficient tables (texelFetch only)
			std::unique_ptr<vk::viewable_image> m_coef_scaler; // coef_scale, 2x64 RGBA (kFilterSize / 4 x kPhaseCount)
			std::unique_ptr<vk::viewable_image> m_coef_usm;    // coef_usm, 2x64 RGBA
			const vk::image_view* m_input_image = nullptr;
			const vk::image_view* m_output_image = nullptr;
			std::array<u32, 28> m_constants_buf {};           // NISConfig without its 256-byte alignment padding (112 bytes)
			bool m_reported_range = false;                    // Logged once: a factor above NIS's 2x design range

			std::vector<glsl::program_input> get_inputs() override;
			void bind_resources(const vk::command_buffer&) override;

			void upload_coefficients(const vk::command_buffer& cmd);

		public:
			scaler_pass();
			void run(const vk::command_buffer& cmd, vk::viewable_image* src, vk::viewable_image* dst, const size2u& input_size, const size2u& output_size);
		};
	}

	class nis_upscale_pass : public upscaler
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
