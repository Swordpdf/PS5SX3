// PS5SX3's port (AI-assisted, 2026-11-15): NVIDIA Image Scaling (NIS) v1.0.3 as a Vulkan output scaling pass, next to RPCS3's FSR 1
// (upscalers/fsr1/fsr_pass.cpp, which this file follows). NIS: https://github.com/NVIDIAGameWorks/NVIDIAImageScaling (MIT license;
// NIS_Config.h, NIS_Scaler.glsl.inc and NIS_Main.glsl.inc in this folder keep NVIDIA's license header).
//
// One compute pass (NVScaler, NIS_SCALER=1): the frame is sampled with a linear clamp sampler, the 64-phase scaler and USM coefficient
// tables from NIS_Config.h are two small RGBA32F (RGBA16F if the driver can't sample RGBA32F) textures uploaded once, the NISConfig
// constants are push constants (112 bytes), and the result lands in an output image of the target size that is blitted to the
// present surface (UPSCALE_AND_COMMIT) or returned, exactly as FSR's EASU + RCAS result is. Sharpness = FidelityFX CAS Sharpening
// Intensity / 100 (NIS's own 0..1 slider; RPCS3's default 50 = NIS's default 0.5).

#include "../../vkutils/barriers.h"
#include "../../vkutils/buffer_object.h"
#include "../../VKHelpers.h"
#include "../../VKRenderPass.h"
#include "../../VKResourceManager.h"

#include "nis_pass.h"

#include "Emu/system_config.h"

#include <cstddef>
#include <cstring>

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#elif defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wold-style-cast"
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wunused-variable"
#endif

#include "NIS_Config.h"

#if defined(__GNUC__)
#pragma GCC diagnostic pop
#elif defined(__clang__)
#pragma clang diagnostic pop
#endif

namespace vk
{
	namespace NIS
	{
		namespace
		{
			// NIS's own dispatch choice for AMD hardware (the PS5 GPU is RDNA 2): 32x24 output pixels per group of 256 threads
			constexpr u32 nis_block_width = NISOptimizer(true, NISGPUArchitecture::AMD_Generic).GetOptimalBlockWidth();
			constexpr u32 nis_block_height = NISOptimizer(true, NISGPUArchitecture::AMD_Generic).GetOptimalBlockHeight();
			constexpr u32 nis_thread_group_size = NISOptimizer(true, NISGPUArchitecture::AMD_Generic).GetOptimalThreadGroupSize();

			// The shader's push constant block is NISConfig up to reserved1; the struct itself is padded to 256 bytes
			constexpr u32 nis_push_constants_size = 112;
			static_assert(offsetof(NISConfig, reserved1) + sizeof(float) == nis_push_constants_size);
			static_assert(sizeof(std::array<u32, 28>) == nis_push_constants_size);

			// Coefficient tables: kPhaseCount rows of kFilterSize floats = kFilterSize / 4 RGBA texels per row
			constexpr u32 coef_texture_width = static_cast<u32>(kFilterSize / 4);
			constexpr u32 coef_texture_height = static_cast<u32>(kPhaseCount);
			static_assert(sizeof(coef_scale) == coef_texture_width * coef_texture_height * 16);
			static_assert(sizeof(coef_usm) == sizeof(coef_scale));
			static_assert(sizeof(coef_scale_fp16) == coef_texture_width * coef_texture_height * 8);
			static_assert(sizeof(coef_usm_fp16) == sizeof(coef_scale_fp16));
		}

		scaler_pass::scaler_pass()
		{
			const char* shader_main =
				#include "NIS_Main.glsl.inc"
			;

			const char* shader_scaler =
				#include "NIS_Scaler.glsl.inc"
			;

			const std::pair<std::string_view, std::string> scaler_replacements[] =
			{
				// NIS_Scaler.h's GLSL texture macros build sampler2D(texture, sampler) from separate objects; RPCS3 binds combined image
				// samplers, so the macros take the sampler2D as it is (the input's sampler is linear clamp, as NIS asks for)
				{ "sampler2D(x, samplerLinearClamp)", "x" },
				{ "sampler2D(x, sampler)", "x" },

				// Upstream bug (GLSL and HLSL alike): int srcBlockStart + uint px is uint, so the first block's -1 wraps to 2^32 - 1 and
				// its two leftmost / topmost tile texels are read from the far edge of the texture instead of the clamped near edge
				// (the first 3 output columns and rows were wrong; seen on lavapipe, gone with the cast)
				{ "(srcBlockStartX + px + kShift)", "(srcBlockStartX + NVI(px) + kShift)" },
				{ "(srcBlockStartY + py + kShift)", "(srcBlockStartY + NVI(py) + kShift)" },
			};

			const std::string definitions =
				"#define NIS_SCALER 1\n"
				"#define NIS_HDR_MODE 0\n"
				"#define NIS_USE_HALF_PRECISION 0\n"
				"#define NIS_VIEWPORT_SUPPORT 0\n"
				"#define NIS_NV12_SUPPORT 0\n"
				"#define NIS_CLAMP_OUTPUT 0\n"
				"#define NIS_TEXTURE_GATHER 0\n"
				"#define NIS_HLSL 0\n"
				"#define NIS_HLSL_6_2 0\n"
				"#define NIS_UNROLL [[unroll]]\n"
				"#define NIS_BLOCK_WIDTH " + std::to_string(nis_block_width) + "\n"
				"#define NIS_BLOCK_HEIGHT " + std::to_string(nis_block_height) + "\n"
				"#define NIS_THREAD_GROUP_SIZE " + std::to_string(nis_thread_group_size);

			const std::pair<std::string_view, std::string> main_replacements[] =
			{
				{ "%NIS_DEFINITIONS%", definitions },
				{ "%NIS_SCALER_IMPORT%", fmt::replace_all(std::string(shader_scaler), scaler_replacements) },
				{ "%push_block%", "push_constant" }
			};

			m_src = fmt::replace_all(std::string(shader_main), main_replacements);

			std::fill(m_constants_buf.begin(), m_constants_buf.end(), 0u);

			// No ssbo usage
			ssbo_count = 0;

			// Enable push constants
			use_push_constants = true;
			push_constants_size = nis_push_constants_size;

			create();
		}

		std::vector<glsl::program_input> scaler_pass::get_inputs()
		{
			std::vector<vk::glsl::program_input> inputs =
			{
				glsl::program_input::make(::glsl::program_domain::glsl_compute_program, "in_texture", vk::glsl::input_type_texture, 0, 0),
				glsl::program_input::make(::glsl::program_domain::glsl_compute_program, "out_texture", vk::glsl::input_type_storage_texture, 0, 1),
				glsl::program_input::make(::glsl::program_domain::glsl_compute_program, "coef_scaler", vk::glsl::input_type_texture, 0, 2),
				glsl::program_input::make(::glsl::program_domain::glsl_compute_program, "coef_usm", vk::glsl::input_type_texture, 0, 3),
			};

			auto result = compute_task::get_inputs();
			result.insert(result.end(), inputs.begin(), inputs.end());
			return result;
		}

		void scaler_pass::bind_resources(const vk::command_buffer& /*cmd*/)
		{
			const auto pdev = vk::get_current_renderer();

			if (!m_sampler)
			{
				m_sampler = std::make_unique<vk::sampler>(*pdev,
					VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
					VK_FALSE, 0.f, 1.f, 0.f, 0.f, VK_FILTER_LINEAR, VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_NEAREST, VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK);
			}

			if (!m_coef_sampler)
			{
				m_coef_sampler = std::make_unique<vk::sampler>(*pdev,
					VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
					VK_FALSE, 0.f, 1.f, 0.f, 0.f, VK_FILTER_NEAREST, VK_FILTER_NEAREST, VK_SAMPLER_MIPMAP_MODE_NEAREST, VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK);
			}

			const auto identity = rsx::default_remap_vector.with_encoding(VK_REMAP_IDENTITY);
			m_program->bind_uniform({ *m_input_image, *m_sampler }, 0, 0);
			m_program->bind_uniform({ *m_output_image }, 0, 1);
			m_program->bind_uniform({ *m_coef_scaler->get_view(identity), *m_coef_sampler }, 0, 2);
			m_program->bind_uniform({ *m_coef_usm->get_view(identity), *m_coef_sampler }, 0, 3);
		}

		void scaler_pass::upload_coefficients(const vk::command_buffer& cmd)
		{
			const auto pdev = vk::get_current_renderer();

			// RGBA32F can always be sampled in Vulkan; the fp16 tables NIS ships are the fallback for a driver that says otherwise
			const VkFlags required_bits = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
			const bool use_fp32 = (pdev->get_format_properties(VK_FORMAT_R32G32B32A32_SFLOAT).optimalTilingFeatures & required_bits) == required_bits;
			const VkFormat format = use_fp32 ? VK_FORMAT_R32G32B32A32_SFLOAT : VK_FORMAT_R16G16B16A16_SFLOAT;
			const void* scaler_data = use_fp32 ? static_cast<const void*>(coef_scale) : static_cast<const void*>(coef_scale_fp16);
			const void* usm_data = use_fp32 ? static_cast<const void*>(coef_usm) : static_cast<const void*>(coef_usm_fp16);
			const u32 table_size = use_fp32 ? u32{sizeof(coef_scale)} : u32{sizeof(coef_scale_fp16)};

			auto make_table = [&]()
			{
				return std::make_unique<vk::viewable_image>(
					*pdev,
					pdev->get_memory_mapping().device_local,
					VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
					VK_IMAGE_TYPE_2D,
					format,
					coef_texture_width, coef_texture_height, 1, 1, 1, VK_SAMPLE_COUNT_1_BIT,
					VK_IMAGE_LAYOUT_UNDEFINED,
					VK_IMAGE_TILING_OPTIMAL,
					VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
					0,
					VMM_ALLOCATION_POOL_UNDEFINED,
					RSX_FORMAT_CLASS_COLOR);
			};

			m_coef_scaler = make_table();
			m_coef_usm = make_table();

			auto staging = std::make_unique<vk::buffer>(*pdev, table_size * 2,
				pdev->get_memory_mapping().host_visible_coherent, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
				VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 0, VMM_ALLOCATION_POOL_UNDEFINED);

			auto dst = static_cast<u8*>(staging->map(0, table_size * 2));
			std::memcpy(dst, scaler_data, table_size);
			std::memcpy(dst + table_size, usm_data, table_size);
			staging->unmap();

			if (vk::is_renderpass_open(cmd))
			{
				vk::end_renderpass(cmd);
			}

			const VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
			vk::viewable_image* tables[] = { m_coef_scaler.get(), m_coef_usm.get() };

			for (u32 i = 0; i < 2; ++i)
			{
				vk::insert_image_memory_barrier(cmd, tables[i]->value,
					VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
					VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
					0, VK_ACCESS_TRANSFER_WRITE_BIT,
					range);

				const VkBufferImageCopy region
				{
					.bufferOffset = table_size * i,
					.bufferRowLength = coef_texture_width,
					.bufferImageHeight = coef_texture_height,
					.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
					.imageOffset = {},
					.imageExtent = { coef_texture_width, coef_texture_height, 1u }
				};
				vkCmdCopyBufferToImage(cmd, staging->value, tables[i]->value, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

				// change_image_layout's barrier into SHADER_READ_ONLY waits in the fragment/vertex stages only: wait in the compute stage
				vk::insert_image_memory_barrier(cmd, tables[i]->value,
					VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
					VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
					VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
					range);

				tables[i]->current_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			}

			// Freed once this command buffer has finished on the GPU
			vk::get_resource_manager()->dispose(staging);

			rsx_log.notice("NIS: coefficient tables uploaded (%s)", use_fp32 ? "RGBA32F" : "RGBA16F");
		}

		void scaler_pass::run(const vk::command_buffer& cmd, vk::viewable_image* src, vk::viewable_image* dst, const size2u& input_size, const size2u& output_size)
		{
			m_input_image = src->get_view(rsx::default_remap_vector.with_encoding(VK_REMAP_IDENTITY));
			m_output_image = dst->get_view(rsx::default_remap_vector.with_encoding(VK_REMAP_IDENTITY));

			if (!m_coef_scaler || !m_coef_usm)
			{
				upload_coefficients(cmd);
			}

			if (!m_program)
			{
				load_program(cmd);
			}

			// NIS sharpness slider 0..1 (0.5 = NVIDIA's default) from FidelityFX CAS Sharpening Intensity 0..100 (RPCS3's default 50)
			const f32 sharpness = static_cast<f32>(g_cfg.video.rcas_sharpening_intensity.get()) / 100.f;

			// NVScalerUpdateConfig also says false when the factor is above 2x (kScale below 0.5), NVIDIA's tuned range; the shader
			// itself has no such limit (the tile it loads only shrinks), so a 720p frame on a 2160p display (3x) is scaled too.
			NISConfig config {};
			const bool in_tuned_range = NVScalerUpdateConfig(config, sharpness,
				0, 0, input_size.width, input_size.height, src->width(), src->height(),
				0, 0, output_size.width, output_size.height, dst->width(), dst->height(),
				NISHDRMode::None);

			if (!in_tuned_range && !m_reported_range)
			{
				m_reported_range = true;
				rsx_log.notice("NIS: %ux%u to %ux%u is more than NIS's 2x design range; scaling anyway", input_size.width, input_size.height, output_size.width, output_size.height);
			}

			std::memcpy(m_constants_buf.data(), &config, nis_push_constants_size);
			vkCmdPushConstants(cmd, m_program->layout(), VK_SHADER_STAGE_COMPUTE_BIT, 0, push_constants_size, m_constants_buf.data());

			const u32 groups_x = utils::aligned_div(output_size.width, nis_block_width);
			const u32 groups_y = utils::aligned_div(output_size.height, nis_block_height);
			compute_task::run(cmd, groups_x, groups_y, 1);
		}
	} // Namespace NIS

	namespace
	{
		// Make the compute pass's writes wait for every earlier read of the image (the previous frame's blit or calibration pass)
		void nis_prepare_output(const vk::command_buffer& cmd, vk::viewable_image* image)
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

	void nis_upscale_pass::dispose_images()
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

	void nis_upscale_pass::initialize_image(u32 output_w, u32 output_h, rsx::flags32_t mode)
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
				rsx_log.warning("NIS is enabled, but the system is out of memory. Will fall back to bilinear upscaling.");
			}
			else
			{
				ensure(!m_output_left && !m_output_right);
				rsx_log.error("NIS is not supported by this driver and hardware combination.");
			}
		}
	}

	vk::viewable_image* nis_upscale_pass::scale_output(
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
				auto cs_nis_task = vk::get_compute_task<vk::NIS::scaler_pass>();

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

				nis_prepare_output(cmd, m_output_data.get());

				// NVScaler
				cs_nis_task->run(cmd, src, m_output_data.get(), input_size, output_size);

				// Cleanup
				src->pop_layout(cmd);

				// Swap input for NIS target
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
