// PS5SX3's port (AI-assisted, 2026-11-15): Snapdragon(TM) Game Super Resolution 1 (SGSR 1) as a Vulkan output scaling pass, next to
// RPCS3's FSR 1 (upscalers/fsr1/fsr_pass.cpp, which this file follows). SGSR: https://github.com/SnapdragonStudios/snapdragon-gsr
// (BSD-3-Clause; sgsr1_shader_mobile.comp.inc in this folder keeps Qualcomm's copyright header and carries the license text).
//
// One compute pass: sgsr1_shader_mobile.frag's filter (RGBA mode) run once per output pixel, the frame sampled with a linear clamp
// sampler (textureLod + textureGather of the green channel), ViewportInfo / output mapping / EdgeSharpness / EdgeThreshold as push
// constants (48 bytes), the result in an output image of the target size that is blitted to the present surface
// (UPSCALE_AND_COMMIT) or returned, exactly as FSR's result is. EdgeSharpness = 1 + FidelityFX CAS Sharpening Intensity / 100, so the
// slider covers SGSR's recommended range 1.0..2.0 (100 = SGSR's default 2.0, RPCS3's default 50 = 1.5); EdgeThreshold stays at
// SGSR's 8/255.

#include "../../vkutils/barriers.h"
#include "../../VKHelpers.h"
#include "../../VKResourceManager.h"

#include "sgsr_pass.h"

#include "Emu/system_config.h"

namespace vk
{
	namespace SGSR
	{
		namespace
		{
			constexpr u32 sgsr_group_size_x = 8;
			constexpr u32 sgsr_group_size_y = 8;
			constexpr u32 sgsr_push_constants_size = 48;
			static_assert(sizeof(std::array<f32, 12>) == sgsr_push_constants_size);

			constexpr f32 sgsr_edge_threshold = 8.f / 255.f;
		}

		sgsr1_pass::sgsr1_pass()
		{
			const char* shader_core =
				#include "sgsr1_shader_mobile.comp.inc"
			;

			const std::pair<std::string_view, std::string> replacement_table[] =
			{
				{ "%push_block%", "push_constant" }
			};

			m_src = fmt::replace_all(std::string(shader_core), replacement_table);

			std::fill(m_constants_buf.begin(), m_constants_buf.end(), 0.f);

			// No ssbo usage
			ssbo_count = 0;

			// Enable push constants
			use_push_constants = true;
			push_constants_size = sgsr_push_constants_size;

			create();
		}

		std::vector<glsl::program_input> sgsr1_pass::get_inputs()
		{
			std::vector<vk::glsl::program_input> inputs =
			{
				glsl::program_input::make(::glsl::program_domain::glsl_compute_program, "ps0", vk::glsl::input_type_texture, 0, 0),
				glsl::program_input::make(::glsl::program_domain::glsl_compute_program, "OutputTexture", vk::glsl::input_type_storage_texture, 0, 1),
			};

			auto result = compute_task::get_inputs();
			result.insert(result.end(), inputs.begin(), inputs.end());
			return result;
		}

		void sgsr1_pass::bind_resources(const vk::command_buffer& /*cmd*/)
		{
			if (!m_sampler)
			{
				const auto pdev = vk::get_current_renderer();
				m_sampler = std::make_unique<vk::sampler>(*pdev,
					VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
					VK_FALSE, 0.f, 1.f, 0.f, 0.f, VK_FILTER_LINEAR, VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_NEAREST, VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK);
			}

			m_program->bind_uniform({ *m_input_image, *m_sampler }, 0, 0);
			m_program->bind_uniform({ *m_output_image }, 0, 1);
		}

		void sgsr1_pass::run(const vk::command_buffer& cmd, vk::viewable_image* src, vk::viewable_image* dst, const size2u& input_size, const size2u& output_size)
		{
			m_input_image = src->get_view(rsx::default_remap_vector.with_encoding(VK_REMAP_IDENTITY));
			m_output_image = dst->get_view(rsx::default_remap_vector.with_encoding(VK_REMAP_IDENTITY));

			if (!m_program)
			{
				load_program(cmd);
			}

			const f32 texture_w = static_cast<f32>(src->width());
			const f32 texture_h = static_cast<f32>(src->height());

			// ViewportInfo[0]: the input texture's texel size and size (the filter works in texels of the whole texture)
			m_constants_buf[0] = 1.f / texture_w;
			m_constants_buf[1] = 1.f / texture_h;
			m_constants_buf[2] = texture_w;
			m_constants_buf[3] = texture_h;

			// OutputInfo: output pixel centre to texture coordinate (the frame is the top-left input_size of the texture), output size
			m_constants_buf[4] = (static_cast<f32>(input_size.width) / texture_w) / static_cast<f32>(output_size.width);
			m_constants_buf[5] = (static_cast<f32>(input_size.height) / texture_h) / static_cast<f32>(output_size.height);
			m_constants_buf[6] = static_cast<f32>(output_size.width);
			m_constants_buf[7] = static_cast<f32>(output_size.height);

			// SgsrParams: EdgeSharpness 1..2 from FidelityFX CAS Sharpening Intensity 0..100, EdgeThreshold
			m_constants_buf[8] = 1.f + static_cast<f32>(g_cfg.video.rcas_sharpening_intensity.get()) / 100.f;
			m_constants_buf[9] = sgsr_edge_threshold;
			m_constants_buf[10] = 0.f;
			m_constants_buf[11] = 0.f;

			vkCmdPushConstants(cmd, m_program->layout(), VK_SHADER_STAGE_COMPUTE_BIT, 0, push_constants_size, m_constants_buf.data());

			const u32 groups_x = utils::aligned_div(output_size.width, sgsr_group_size_x);
			const u32 groups_y = utils::aligned_div(output_size.height, sgsr_group_size_y);
			compute_task::run(cmd, groups_x, groups_y, 1);
		}
	} // Namespace SGSR

	namespace
	{
		// Make the compute pass's writes wait for every earlier read of the image (the previous frame's blit or calibration pass)
		void sgsr_prepare_output(const vk::command_buffer& cmd, vk::viewable_image* image)
		{
			vk::insert_image_memory_barrier(cmd,
				image->value,
				image->current_layout, VK_IMAGE_LAYOUT_GENERAL,
				VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
				VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
				VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
				VK_ACCESS_SHADER_WRITE_BIT,
				{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 });

			image->current_layout = VK_IMAGE_LAYOUT_GENERAL;
		}
	}

	void sgsr_upscale_pass::dispose_images()
	{
		auto safe_delete = [](auto& data)
		{
			if (data && data->value)
			{
				vk::get_resource_manager()->dispose(data);
			}
			else if (data)
			{
				data.reset();
			}
		};

		safe_delete(m_output_left);
		safe_delete(m_output_right);
	}

	void sgsr_upscale_pass::initialize_image(u32 output_w, u32 output_h, rsx::flags32_t mode)
	{
		dispose_images();

		const auto pdev = vk::get_current_renderer();
		auto initialize_image_impl = [pdev, output_w, output_h](VkImageUsageFlags usage, VkFormat format)
		{
			return std::make_unique<vk::viewable_image>(
				*pdev,                                               // Owner
				pdev->get_memory_mapping().device_local,             // Must be in device optimal memory
				VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
				VK_IMAGE_TYPE_2D,
				format,
				output_w, output_h, 1, 1, 1, VK_SAMPLE_COUNT_1_BIT,  // Dimensions (w, h, d, mips, layers, samples)
				VK_IMAGE_LAYOUT_UNDEFINED,
				VK_IMAGE_TILING_OPTIMAL,
				usage,
				VK_IMAGE_CREATE_ALLOW_NULL_RPCS3,                    // Allow creation to fail if there is no memory
				VMM_ALLOCATION_POOL_SWAPCHAIN,
				RSX_FORMAT_CLASS_COLOR);
		};

		const VkFlags usage_mask_output = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

		bool failed = true;
		VkFormat data_format = VK_FORMAT_UNDEFINED;

		// Same formats as FSR: the shader stores rgba8, BGRA8 first with RGBA8 as the fallback
		std::array<VkFormat, 2> supported_formats = { VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM };
		for (const auto& format : supported_formats)
		{
			const VkFlags all_required_bits = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
			if ((pdev->get_format_properties(format).optimalTilingFeatures & all_required_bits) == all_required_bits)
			{
				data_format = format;
				failed = false;
				break;
			}
		}

		if ((mode & UPSCALE_LEFT_VIEW) && !failed)
		{
			m_output_left = initialize_image_impl(usage_mask_output, data_format);
			failed |= (m_output_left->value == VK_NULL_HANDLE);
		}

		if ((mode & UPSCALE_RIGHT_VIEW) && !failed)
		{
			m_output_right = initialize_image_impl(usage_mask_output, data_format);
			failed |= (m_output_right->value == VK_NULL_HANDLE);
		}

		if (failed)
		{
			if (data_format != VK_FORMAT_UNDEFINED)
			{
				dispose_images();
				rsx_log.warning("SGSR is enabled, but the system is out of memory. Will fall back to bilinear upscaling.");
			}
			else
			{
				ensure(!m_output_left && !m_output_right);
				rsx_log.error("SGSR is not supported by this driver and hardware combination.");
			}
		}
	}

	vk::viewable_image* sgsr_upscale_pass::scale_output(
		const vk::command_buffer& cmd,
		vk::viewable_image* src,
		VkImage present_surface,
		VkImageLayout present_surface_layout,
		const VkImageBlit& request,
		rsx::flags32_t mode)
	{
		size2u input_size, output_size;
		input_size.width = std::abs(request.srcOffsets[1].x - request.srcOffsets[0].x);
		input_size.height = std::abs(request.srcOffsets[1].y - request.srcOffsets[0].y);
		output_size.width = std::abs(request.dstOffsets[1].x - request.dstOffsets[0].x);
		output_size.height = std::abs(request.dstOffsets[1].y - request.dstOffsets[0].y);

		auto src_image = src;
		auto target_image = present_surface;
		auto target_image_layout = present_surface_layout;
		auto output_request = request;

		if (input_size.width < output_size.width && input_size.height < output_size.height)
		{
			// Cannot upscale both LEFT and RIGHT images at the same time.
			// Default maps to LEFT for simplicity
			ensure((mode & (UPSCALE_LEFT_VIEW | UPSCALE_RIGHT_VIEW)) != (UPSCALE_LEFT_VIEW | UPSCALE_RIGHT_VIEW));

			auto& m_output_data = (mode & UPSCALE_LEFT_VIEW) ? m_output_left : m_output_right;
			if (!m_output_data || m_output_data->width() != output_size.width || m_output_data->height() != output_size.height)
			{
				initialize_image(output_size.width, output_size.height, mode);
			}

			if (m_output_data)
			{
				auto cs_sgsr_task = vk::get_compute_task<vk::SGSR::sgsr1_pass>();

				// The frame: shader-readable, and its colour/transfer writes visible to the compute stage
				src->push_layout(cmd, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
				vk::insert_image_memory_barrier(cmd,
					src->value,
					src->current_layout, src->current_layout,
					VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
					VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
					VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
					VK_ACCESS_SHADER_READ_BIT,
					{ src->aspect(), 0, 1, 0, 1 });

				sgsr_prepare_output(cmd, m_output_data.get());

				// SGSR
				cs_sgsr_task->run(cmd, src, m_output_data.get(), input_size, output_size);

				// Cleanup
				src->pop_layout(cmd);

				// Swap input for SGSR target
				src_image = m_output_data.get();

				// Update output parameters to match expected output
				if (mode & UPSCALE_AND_COMMIT)
				{
					// Explicit CS-Transfer barrier
					vk::insert_image_memory_barrier(cmd,
						m_output_data->value,
						m_output_data->current_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
						VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
						VK_PIPELINE_STAGE_TRANSFER_BIT,
						VK_ACCESS_SHADER_WRITE_BIT,
						VK_ACCESS_TRANSFER_READ_BIT,
						{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 });

					m_output_data->current_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

					output_request.srcOffsets[0].x = 0;
					output_request.srcOffsets[1].x = output_size.width;
					output_request.srcOffsets[0].y = 0;
					output_request.srcOffsets[1].y = output_size.height;

					// Preserve mirroring/flipping
					if (request.srcOffsets[0].x > request.srcOffsets[1].x)
					{
						std::swap(output_request.srcOffsets[0].x, output_request.srcOffsets[1].x);
					}

					if (request.srcOffsets[0].y > request.srcOffsets[1].y)
					{
						std::swap(output_request.srcOffsets[0].y, output_request.srcOffsets[1].y);
					}
				}
				else
				{
					// The caller samples or blits the returned image (it stays in GENERAL); change_image_layout's barrier out of GENERAL
					// does not wait for compute writes
					vk::insert_image_memory_barrier(cmd,
						m_output_data->value,
						m_output_data->current_layout, m_output_data->current_layout,
						VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
						VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
						VK_ACCESS_SHADER_WRITE_BIT,
						VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
						{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 });
				}
			}
		}

		if (mode & UPSCALE_AND_COMMIT)
		{
			src_image->push_layout(cmd, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
			vkCmdBlitImage(cmd, src_image->value, src_image->current_layout, target_image, target_image_layout, 1, &output_request, VK_FILTER_LINEAR);
			src_image->pop_layout(cmd);
			return nullptr;
		}

		return src_image;
	}
}
