#include "stdafx.h"
#include "fsr4_pass.h"

#include "../VKHelpers.h"
#include "../vkutils/barriers.h"
#include "Emu/system_config.h"

#include <ps5fsr4/ps5_fsr4.h>

namespace vk
{
	namespace
	{
		constexpr VkImageSubresourceRange color_range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

		std::unique_ptr<vk::viewable_image> make_fsr4_image(u32 width, u32 height, VkFormat format, VkImageUsageFlags usage)
		{
			const auto device = vk::get_current_renderer();
			return std::make_unique<vk::viewable_image>(
				*device,
				device->get_memory_mapping().device_local,
				VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
				VK_IMAGE_TYPE_2D,
				format,
				width, height, 1, 1, 1, VK_SAMPLE_COUNT_1_BIT,
				VK_IMAGE_LAYOUT_UNDEFINED,
				VK_IMAGE_TILING_OPTIMAL,
				usage,
				VK_IMAGE_CREATE_ALLOW_NULL_RPCS3,
				VMM_ALLOCATION_POOL_SWAPCHAIN,
				RSX_FORMAT_CLASS_COLOR);
		}

		bool supports_format(const vk::render_device& device, VkFormat format, VkFormatFeatureFlags required)
		{
			return (device.get_format_properties(format).optimalTilingFeatures & required) == required;
		}

		VkImageView identity_view(vk::viewable_image& image)
		{
			return image.get_view(rsx::default_remap_vector.with_encoding(VK_REMAP_IDENTITY))->value;
		}
	}

	fsr4_upscale_pass::~fsr4_upscale_pass()
	{
		destroy_context();
	}

	void fsr4_upscale_pass::destroy_context()
	{
		if (m_context)
		{
			ps5fsr4_context_destroy(m_context);
			m_context = nullptr;
		}

		m_output.reset();
		m_motion.reset();
		m_depth.reset();
		m_color.reset();
		m_input_width = m_input_height = 0;
		m_output_width = m_output_height = 0;
	}

	bool fsr4_upscale_pass::initialize(u32 input_width, u32 input_height, u32 output_width, u32 output_height)
	{
		destroy_context();
		m_failed = false;

		const auto device = vk::get_current_renderer();
		const VkFormatFeatureFlags sampled_transfer = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
		const VkFormatFeatureFlags storage_transfer = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;

		if (!device->get_shader_types_support().allow_int8 ||
			!supports_format(*device, VK_FORMAT_R16G16B16A16_SFLOAT, sampled_transfer) ||
			!supports_format(*device, VK_FORMAT_R32_SFLOAT, sampled_transfer) ||
			!supports_format(*device, VK_FORMAT_R32G32B32A32_SFLOAT, sampled_transfer | storage_transfer))
		{
			rsx_log.error("FSR4: required shaderInt8 or image formats are unavailable; using bilinear scaling.");
			m_failed = true;
			return false;
		}

		m_color = make_fsr4_image(input_width, input_height, VK_FORMAT_R16G16B16A16_SFLOAT,
			VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
		m_depth = make_fsr4_image(input_width, input_height, VK_FORMAT_R32_SFLOAT,
			VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
		m_motion = make_fsr4_image(input_width, input_height, VK_FORMAT_R32G32B32A32_SFLOAT,
			VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
		m_output = make_fsr4_image(output_width, output_height, VK_FORMAT_R32G32B32A32_SFLOAT,
			VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);

		if (!m_color->value || !m_depth->value || !m_motion->value || !m_output->value)
		{
			rsx_log.error("FSR4: image allocation failed; using bilinear scaling.");
			destroy_context();
			m_failed = true;
			return false;
		}

		ps5fsr4_context_desc context_desc{};
		context_desc.struct_size = sizeof(context_desc);
		context_desc.physical_device = static_cast<VkPhysicalDevice>(device->gpu());
		context_desc.device = static_cast<VkDevice>(*device);
		context_desc.max_render_width = input_width;
		context_desc.max_render_height = input_height;
		context_desc.output_width = output_width;
		context_desc.output_height = output_height;
		context_desc.flags = 0;

		const ps5fsr4_result result = ps5fsr4_context_create(&context_desc, &m_context);
		if (result != PS5FSR4_OK)
		{
			rsx_log.error("FSR4: context creation failed (%d); using bilinear scaling.", static_cast<int>(result));
			destroy_context();
			m_failed = true;
			return false;
		}

		m_input_width = input_width;
		m_input_height = input_height;
		m_output_width = output_width;
		m_output_height = output_height;
		m_reported = false;
		return true;
	}

	vk::viewable_image* fsr4_upscale_pass::scale_output(
		const vk::command_buffer& cmd,
		vk::viewable_image* src,
		VkImage present_surface,
		VkImageLayout present_surface_layout,
		const VkImageBlit& request,
		rsx::flags32_t mode)
	{
		const u32 input_width = std::abs(request.srcOffsets[1].x - request.srcOffsets[0].x);
		const u32 input_height = std::abs(request.srcOffsets[1].y - request.srcOffsets[0].y);
		const u32 output_width = std::abs(request.dstOffsets[1].x - request.dstOffsets[0].x);
		const u32 output_height = std::abs(request.dstOffsets[1].y - request.dstOffsets[0].y);

		if (!input_width || !input_height || input_width >= output_width || input_height >= output_height)
		{
			return m_fallback.scale_output(cmd, src, present_surface, present_surface_layout, request, mode);
		}

		if (m_failed)
		{
			return m_fallback.scale_output(cmd, src, present_surface, present_surface_layout, request, mode);
		}

		if (!m_context || input_width != m_input_width || input_height != m_input_height ||
			output_width != m_output_width || output_height != m_output_height)
		{
			if (!initialize(input_width, input_height, output_width, output_height))
			{
				return m_fallback.scale_output(cmd, src, present_surface, present_surface_layout, request, mode);
			}
		}

		VkImageBlit input_blit = request;
		input_blit.dstOffsets[0] = {0, 0, 0};
		input_blit.dstOffsets[1] = {static_cast<s32>(input_width), static_cast<s32>(input_height), 1};
		input_blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};

		m_color->change_layout(cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		src->push_layout(cmd, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		vkCmdBlitImage(cmd, src->value, src->current_layout, m_color->value, m_color->current_layout, 1, &input_blit, VK_FILTER_LINEAR);
		src->pop_layout(cmd);

		vk::insert_image_memory_barrier(cmd, m_color->value,
			m_color->current_layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, color_range);
		m_color->current_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

		const VkClearColorValue depth_clear{{1.f, 0.f, 0.f, 0.f}};
		const VkClearColorValue motion_clear{{0.f, 0.f, 0.f, 0.f}};
		for (const auto& [image, clear] : std::array<std::pair<vk::viewable_image*, const VkClearColorValue*>, 2>{{
			{m_depth.get(), &depth_clear}, {m_motion.get(), &motion_clear}}})
		{
			image->change_layout(cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
			vkCmdClearColorImage(cmd, image->value, image->current_layout, clear, 1, &color_range);
			vk::insert_image_memory_barrier(cmd, image->value,
				image->current_layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
				VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, color_range);
			image->current_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		}

		m_output->change_layout(cmd, VK_IMAGE_LAYOUT_GENERAL);

		ps5fsr4_dispatch_desc dispatch{};
		dispatch.struct_size = sizeof(dispatch);
		dispatch.command_buffer = cmd;
		dispatch.color = identity_view(*m_color);
		dispatch.depth = identity_view(*m_depth);
		dispatch.motion_vectors = identity_view(*m_motion);
		dispatch.output = identity_view(*m_output);
		dispatch.color_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		dispatch.depth_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		dispatch.motion_vectors_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		dispatch.render_width = input_width;
		dispatch.render_height = input_height;
		dispatch.motion_vector_scale_x = static_cast<f32>(input_width);
		dispatch.motion_vector_scale_y = static_cast<f32>(input_height);
		dispatch.pre_exposure = 1.f;
		dispatch.frame_time_delta_ms = 16.666667f;
		dispatch.camera_near = 0.1f;
		dispatch.camera_far = 1000.f;
		dispatch.camera_fov_vertical = 1.04719755f;
		// RPCS3 does not have generic access to a title's semantic depth, motion
		// vectors and jitter at flip time. Resetting avoids feeding false history
		// into the temporal network and prevents ghosting/corruption.
		dispatch.reset = 1;
		dispatch.enable_sharpening = 1;
		dispatch.sharpness = std::clamp(g_cfg.video.rcas_sharpening_intensity.get() / 100.f, 0.f, 1.f);

		const ps5fsr4_result result = ps5fsr4_dispatch(m_context, &dispatch);
		if (result != PS5FSR4_OK)
		{
			rsx_log.error("FSR4: dispatch failed (%d); falling back to bilinear scaling.", static_cast<int>(result));
			m_failed = true;
			return m_fallback.scale_output(cmd, src, present_surface, present_surface_layout, request, mode);
		}

		if (!m_reported)
		{
			rsx_log.success("FSR4: active %ux%u -> %ux%u (neutral depth/motion, temporal history reset).",
				input_width, input_height, output_width, output_height);
			m_reported = true;
		}

		if (mode & UPSCALE_AND_COMMIT)
		{
			ensure(present_surface);
			vk::insert_image_memory_barrier(cmd, m_output->value,
				m_output->current_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
				VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, color_range);
			m_output->current_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

			VkImageBlit output_blit = request;
			output_blit.srcOffsets[0] = {0, 0, 0};
			output_blit.srcOffsets[1] = {static_cast<s32>(output_width), static_cast<s32>(output_height), 1};
			output_blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
			vkCmdBlitImage(cmd, m_output->value, m_output->current_layout,
				present_surface, present_surface_layout, 1, &output_blit, VK_FILTER_LINEAR);
			return nullptr;
		}

		return m_output.get();
	}
}
