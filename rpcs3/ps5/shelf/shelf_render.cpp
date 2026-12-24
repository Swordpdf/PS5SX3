// RPCS3-PS5 launcher ("the shelf"): the Vulkan renderer (see shelf_render.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "shelf_render.h"

#include <algorithm>
#include <cstddef>
#include <cstring>

namespace shelf
{
#include "shelf_shaders.inc"

	namespace
	{
		struct bg_push
		{
			float screen[4];
			float a_xf[4];
			float b_xf[4];
			float mixp[4];
			float accent[4];
			float scrim[4];
			float misc[4];
			float theme[4]; // the XMB's background (shaders/bg.frag): its colour, and w = 1 to draw it
		};

		struct ui_push
		{
			float screen[4];
			float flags[4];
		};

		static_assert(sizeof(bg_push) <= 128 && sizeof(ui_push) <= 128, "push constants of at most 128 bytes");

		bool is_srgb(VkFormat f)
		{
			return f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_SRGB;
		}

		uint32_t bytes_per_pixel(VkFormat f)
		{
			return f == VK_FORMAT_R8_UNORM ? 1u : 4u;
		}
	}

	bool renderer::fail(const char* what, VkResult r)
	{
		m_error = std::string(what) + " failed (VkResult " + std::to_string(static_cast<int>(r)) + ")";
		return false;
	}

	uint32_t renderer::find_memory(uint32_t type_bits, VkMemoryPropertyFlags want) const
	{
		for (uint32_t i = 0; i < m_mem.memoryTypeCount; i++)
		{
			if ((type_bits & (1u << i)) && (m_mem.memoryTypes[i].propertyFlags & want) == want)
			{
				return i;
			}
		}

		return UINT32_MAX;
	}

	bool renderer::create_buffer(VkDeviceSize size, VkBufferUsageFlags usage, buffer& out)
	{
		VkBufferCreateInfo info{};
		info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		info.size = size;
		info.usage = usage;
		info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

		VkResult r = vkCreateBuffer(m_dev, &info, nullptr, &out.handle);

		if (r != VK_SUCCESS)
		{
			return fail("vkCreateBuffer", r);
		}

		VkMemoryRequirements req{};
		vkGetBufferMemoryRequirements(m_dev, out.handle, &req);

		uint32_t type = find_memory(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);

		if (type == UINT32_MAX)
		{
			m_error = "no host-visible memory for a buffer";
			vkDestroyBuffer(m_dev, out.handle, nullptr);
			out.handle = VK_NULL_HANDLE;
			return false;
		}

		VkMemoryAllocateInfo alloc{};
		alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		alloc.allocationSize = req.size;
		alloc.memoryTypeIndex = type;

		r = vkAllocateMemory(m_dev, &alloc, nullptr, &out.memory);

		if (r != VK_SUCCESS)
		{
			vkDestroyBuffer(m_dev, out.handle, nullptr);
			out.handle = VK_NULL_HANDLE;
			return fail("vkAllocateMemory (buffer)", r);
		}

		r = vkBindBufferMemory(m_dev, out.handle, out.memory, 0);

		if (r == VK_SUCCESS)
		{
			r = vkMapMemory(m_dev, out.memory, 0, VK_WHOLE_SIZE, 0, &out.mapped);
		}

		if (r != VK_SUCCESS)
		{
			destroy_buffer(out);
			return fail("binding or mapping a buffer", r);
		}

		out.size = req.size;
		return true;
	}

	void renderer::destroy_buffer(buffer& b)
	{
		if (b.mapped)
		{
			vkUnmapMemory(m_dev, b.memory);
		}

		if (b.handle)
		{
			vkDestroyBuffer(m_dev, b.handle, nullptr);
		}

		if (b.memory)
		{
			vkFreeMemory(m_dev, b.memory, nullptr);
		}

		b = buffer{};
	}

	VkShaderModule renderer::make_module(const uint32_t* words, size_t bytes)
	{
		VkShaderModuleCreateInfo info{};
		info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
		info.codeSize = bytes;
		info.pCode = words;
		VkShaderModule module = VK_NULL_HANDLE;
		const VkResult r = vkCreateShaderModule(m_dev, &info, nullptr, &module);

		if (r != VK_SUCCESS)
		{
			fail("vkCreateShaderModule", r);
			return VK_NULL_HANDLE;
		}

		return module;
	}

	void renderer::barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags src_access, VkAccessFlags dst_access,
		VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage)
	{
		VkImageMemoryBarrier b{};
		b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		b.srcAccessMask = src_access;
		b.dstAccessMask = dst_access;
		b.oldLayout = from;
		b.newLayout = to;
		b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.image = image;
		b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
		vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
	}

	bool renderer::create_pipelines()
	{
		// The render pass: one colour attachment, every pixel of which the background writes.
		{
			VkAttachmentDescription att{};
			att.format = m_format;
			att.samples = VK_SAMPLE_COUNT_1_BIT;
			att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
			att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
			att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
			att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
			att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			att.finalLayout = m_final_layout;

			VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
			VkSubpassDescription sub{};
			sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
			sub.colorAttachmentCount = 1;
			sub.pColorAttachments = &ref;

			VkSubpassDependency dep{};
			dep.srcSubpass = VK_SUBPASS_EXTERNAL;
			dep.dstSubpass = 0;
			dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
			dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
			dep.srcAccessMask = 0;
			dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

			VkRenderPassCreateInfo info{};
			info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
			info.attachmentCount = 1;
			info.pAttachments = &att;
			info.subpassCount = 1;
			info.pSubpasses = &sub;
			info.dependencyCount = 1;
			info.pDependencies = &dep;

			const VkResult r = vkCreateRenderPass(m_dev, &info, nullptr, &m_pass);

			if (r != VK_SUCCESS)
			{
				return fail("vkCreateRenderPass", r);
			}
		}

		// The descriptor sets: one picture for the UI's, four for the background's.
		const auto make_set_layout = [&](uint32_t count, VkDescriptorSetLayout& out)
		{
			VkDescriptorSetLayoutBinding bindings[4]{};

			for (uint32_t i = 0; i < count; i++)
			{
				bindings[i].binding = i;
				bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
				bindings[i].descriptorCount = 1;
				bindings[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
			}

			VkDescriptorSetLayoutCreateInfo info{};
			info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
			info.bindingCount = count;
			info.pBindings = bindings;
			return vkCreateDescriptorSetLayout(m_dev, &info, nullptr, &out);
		};

		VkResult r = make_set_layout(1, m_ui_set_layout);

		if (r == VK_SUCCESS)
		{
			r = make_set_layout(4, m_bg_set_layout);
		}

		if (r != VK_SUCCESS)
		{
			return fail("vkCreateDescriptorSetLayout", r);
		}

		const auto make_pipeline_layout = [&](VkDescriptorSetLayout set_layout, VkPipelineLayout& out)
		{
			VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 128};
			VkPipelineLayoutCreateInfo info{};
			info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
			info.setLayoutCount = 1;
			info.pSetLayouts = &set_layout;
			info.pushConstantRangeCount = 1;
			info.pPushConstantRanges = &range;
			return vkCreatePipelineLayout(m_dev, &info, nullptr, &out);
		};

		r = make_pipeline_layout(m_ui_set_layout, m_ui_layout);

		if (r == VK_SUCCESS)
		{
			r = make_pipeline_layout(m_bg_set_layout, m_bg_layout);
		}

		if (r != VK_SUCCESS)
		{
			return fail("vkCreatePipelineLayout", r);
		}

		// The pool: a set for each picture, and one for each frame's background.
		{
			VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, k_max_sets + 4 * k_slots};
			VkDescriptorPoolCreateInfo info{};
			info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
			info.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
			info.maxSets = k_max_sets + k_slots;
			info.poolSizeCount = 1;
			info.pPoolSizes = &size;
			r = vkCreateDescriptorPool(m_dev, &info, nullptr, &m_pool);

			if (r != VK_SUCCESS)
			{
				return fail("vkCreateDescriptorPool", r);
			}
		}

		{
			VkSamplerCreateInfo info{};
			info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
			info.magFilter = VK_FILTER_LINEAR;
			info.minFilter = VK_FILTER_LINEAR;
			info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
			info.addressModeU = info.addressModeV = info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
			info.maxLod = 0.0f;
			info.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
			r = vkCreateSampler(m_dev, &info, nullptr, &m_sampler);

			if (r != VK_SUCCESS)
			{
				return fail("vkCreateSampler", r);
			}
		}

		// The pipelines.
		const VkShaderModule bg_vert = make_module(shelf_spv_bg_vert, sizeof(shelf_spv_bg_vert));
		const VkShaderModule bg_frag = make_module(shelf_spv_bg_frag, sizeof(shelf_spv_bg_frag));
		const VkShaderModule ui_vert = make_module(shelf_spv_ui_vert, sizeof(shelf_spv_ui_vert));
		const VkShaderModule ui_frag = make_module(shelf_spv_ui_frag, sizeof(shelf_spv_ui_frag));

		bool ok = bg_vert && bg_frag && ui_vert && ui_frag;

		if (ok)
		{
			const VkDynamicState dynamic[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
			VkPipelineDynamicStateCreateInfo dynamic_state{};
			dynamic_state.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
			dynamic_state.dynamicStateCount = 2;
			dynamic_state.pDynamicStates = dynamic;

			VkPipelineViewportStateCreateInfo viewport{};
			viewport.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
			viewport.viewportCount = 1;
			viewport.scissorCount = 1;

			VkPipelineRasterizationStateCreateInfo raster{};
			raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
			raster.polygonMode = VK_POLYGON_MODE_FILL;
			raster.cullMode = VK_CULL_MODE_NONE;
			raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
			raster.lineWidth = 1.0f;

			VkPipelineMultisampleStateCreateInfo multisample{};
			multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
			multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

			VkPipelineInputAssemblyStateCreateInfo assembly{};
			assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
			assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

			VkPipelineColorBlendAttachmentState opaque{};
			opaque.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

			VkPipelineColorBlendAttachmentState blend = opaque;
			blend.blendEnable = VK_TRUE;
			blend.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
			blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
			blend.colorBlendOp = VK_BLEND_OP_ADD;
			blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
			blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
			blend.alphaBlendOp = VK_BLEND_OP_ADD;

			VkPipelineColorBlendStateCreateInfo blend_state{};
			blend_state.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
			blend_state.attachmentCount = 1;

			VkPipelineShaderStageCreateInfo stages[2]{};
			stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
			stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
			stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
			stages[0].pName = stages[1].pName = "main";

			VkGraphicsPipelineCreateInfo pipeline{};
			pipeline.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
			pipeline.stageCount = 2;
			pipeline.pStages = stages;
			pipeline.pInputAssemblyState = &assembly;
			pipeline.pViewportState = &viewport;
			pipeline.pRasterizationState = &raster;
			pipeline.pMultisampleState = &multisample;
			pipeline.pColorBlendState = &blend_state;
			pipeline.pDynamicState = &dynamic_state;
			pipeline.renderPass = m_pass;
			pipeline.subpass = 0;

			// The background: no vertices, no blending.
			{
				VkPipelineVertexInputStateCreateInfo none{};
				none.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
				blend_state.pAttachments = &opaque;
				stages[0].module = bg_vert;
				stages[1].module = bg_frag;
				pipeline.pVertexInputState = &none;
				pipeline.layout = m_bg_layout;
				r = vkCreateGraphicsPipelines(m_dev, VK_NULL_HANDLE, 1, &pipeline, nullptr, &m_bg);

				if (r != VK_SUCCESS)
				{
					ok = false;
					fail("vkCreateGraphicsPipelines (background)", r);
				}
			}

			// The interface: shelf::vertex, blended over what is there.
			if (ok)
			{
				VkVertexInputBindingDescription binding{0, sizeof(vertex), VK_VERTEX_INPUT_RATE_VERTEX};
				VkVertexInputAttributeDescription attributes[7] = {
					{0, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(vertex, x)},
					{1, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(vertex, u)},
					{2, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(vertex, lx)},
					{3, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(vertex, c0)},
					{4, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(vertex, c1)},
					{5, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(vertex, p0)},
					{6, 0, VK_FORMAT_R32_SFLOAT, offsetof(vertex, q)},
				};

				VkPipelineVertexInputStateCreateInfo input{};
				input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
				input.vertexBindingDescriptionCount = 1;
				input.pVertexBindingDescriptions = &binding;
				input.vertexAttributeDescriptionCount = 7;
				input.pVertexAttributeDescriptions = attributes;

				blend_state.pAttachments = &blend;
				stages[0].module = ui_vert;
				stages[1].module = ui_frag;
				pipeline.pVertexInputState = &input;
				pipeline.layout = m_ui_layout;
				r = vkCreateGraphicsPipelines(m_dev, VK_NULL_HANDLE, 1, &pipeline, nullptr, &m_ui);

				if (r != VK_SUCCESS)
				{
					ok = false;
					fail("vkCreateGraphicsPipelines (interface)", r);
				}
			}
		}

		for (const VkShaderModule module : {bg_vert, bg_frag, ui_vert, ui_frag})
		{
			if (module)
			{
				vkDestroyShaderModule(m_dev, module, nullptr);
			}
		}

		return ok;
	}

	bool renderer::init(const render_target& target)
	{
		if (m_ready)
		{
			return true;
		}

		m_dev = target.device;
		m_pd = target.physical_device;
		m_queue = target.queue;
		m_queue_family = target.queue_family;
		m_width = target.width;
		m_height = target.height;
		m_format = target.format;
		m_final_layout = target.final_layout;
		m_images = target.images;
		vkGetPhysicalDeviceMemoryProperties(m_pd, &m_mem);

		if (!create_pipelines())
		{
			shutdown();
			return false;
		}

		// The views and framebuffers of the display's images.
		for (const VkImage image : m_images)
		{
			VkImageViewCreateInfo view_info{};
			view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
			view_info.image = image;
			view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
			view_info.format = m_format;
			view_info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

			VkImageView view = VK_NULL_HANDLE;
			VkResult r = vkCreateImageView(m_dev, &view_info, nullptr, &view);

			if (r != VK_SUCCESS)
			{
				fail("vkCreateImageView (display image)", r);
				shutdown();
				return false;
			}

			m_views.push_back(view);

			VkFramebufferCreateInfo fb_info{};
			fb_info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
			fb_info.renderPass = m_pass;
			fb_info.attachmentCount = 1;
			fb_info.pAttachments = &view;
			fb_info.width = m_width;
			fb_info.height = m_height;
			fb_info.layers = 1;

			VkFramebuffer fb = VK_NULL_HANDLE;
			r = vkCreateFramebuffer(m_dev, &fb_info, nullptr, &fb);

			if (r != VK_SUCCESS)
			{
				fail("vkCreateFramebuffer", r);
				shutdown();
				return false;
			}

			m_framebuffers.push_back(fb);
		}

		// The command buffers, fences and per-frame background sets.
		{
			VkCommandPoolCreateInfo pool_info{};
			pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
			pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
			pool_info.queueFamilyIndex = m_queue_family;
			VkResult r = vkCreateCommandPool(m_dev, &pool_info, nullptr, &m_cmd_pool);

			if (r != VK_SUCCESS)
			{
				fail("vkCreateCommandPool", r);
				shutdown();
				return false;
			}

			for (slot& s : m_slots)
			{
				VkCommandBufferAllocateInfo alloc{};
				alloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
				alloc.commandPool = m_cmd_pool;
				alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
				alloc.commandBufferCount = 1;
				r = vkAllocateCommandBuffers(m_dev, &alloc, &s.cmd);

				if (r == VK_SUCCESS)
				{
					VkFenceCreateInfo fence_info{};
					fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
					r = vkCreateFence(m_dev, &fence_info, nullptr, &s.fence);
				}

				if (r == VK_SUCCESS)
				{
					VkDescriptorSetAllocateInfo set_info{};
					set_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
					set_info.descriptorPool = m_pool;
					set_info.descriptorSetCount = 1;
					set_info.pSetLayouts = &m_bg_set_layout;
					r = vkAllocateDescriptorSets(m_dev, &set_info, &s.bg_set);
				}

				if (r != VK_SUCCESS)
				{
					fail("creating a frame's command buffer, fence or descriptor set", r);
					shutdown();
					return false;
				}
			}
		}

		const uint32_t black = 0xff000000u;
		m_black = create_texture(1, 1, VK_FORMAT_R8G8B8A8_UNORM, &black);

		if (!m_black)
		{
			shutdown();
			return false;
		}

		m_ready = true;
		return true;
	}

	void renderer::reclaim(slot& s)
	{
		for (buffer& b : s.dead_buffers)
		{
			destroy_buffer(b);
		}

		s.dead_buffers.clear();

		for (texture* t : s.dead_textures)
		{
			free_texture(t);
		}

		s.dead_textures.clear();
	}

	void renderer::free_texture(texture* t)
	{
		if (!t)
		{
			return;
		}

		if (t->set)
		{
			vkFreeDescriptorSets(m_dev, m_pool, 1, &t->set);
		}

		if (t->view)
		{
			vkDestroyImageView(m_dev, t->view, nullptr);
		}

		if (t->image)
		{
			vkDestroyImage(m_dev, t->image, nullptr);
		}

		if (t->memory)
		{
			vkFreeMemory(m_dev, t->memory, nullptr);
		}

		delete t;
	}

	void renderer::shutdown()
	{
		if (m_dev == VK_NULL_HANDLE)
		{
			return;
		}

		vkDeviceWaitIdle(m_dev);

		for (upload& u : m_pending)
		{
			destroy_buffer(u.staging);
		}

		m_pending.clear();

		for (slot& s : m_slots)
		{
			reclaim(s);
			destroy_buffer(s.vertices);

			if (s.bg_set)
			{
				vkFreeDescriptorSets(m_dev, m_pool, 1, &s.bg_set);
			}

			if (s.fence)
			{
				vkDestroyFence(m_dev, s.fence, nullptr);
			}

			if (s.cmd)
			{
				vkFreeCommandBuffers(m_dev, m_cmd_pool, 1, &s.cmd);
			}

			s = slot{};
		}

		free_texture(m_black);
		free_texture(m_atlas);
		m_black = m_atlas = nullptr;

		if (m_cmd_pool)
		{
			vkDestroyCommandPool(m_dev, m_cmd_pool, nullptr);
			m_cmd_pool = VK_NULL_HANDLE;
		}

		for (const VkFramebuffer fb : m_framebuffers)
		{
			vkDestroyFramebuffer(m_dev, fb, nullptr);
		}

		for (const VkImageView view : m_views)
		{
			vkDestroyImageView(m_dev, view, nullptr);
		}

		m_framebuffers.clear();
		m_views.clear();

		const auto destroy = [&](auto& handle, auto&& fn)
		{
			if (handle)
			{
				fn(m_dev, handle, nullptr);
				handle = nullptr;
			}
		};

		destroy(m_bg, vkDestroyPipeline);
		destroy(m_ui, vkDestroyPipeline);
		destroy(m_bg_layout, vkDestroyPipelineLayout);
		destroy(m_ui_layout, vkDestroyPipelineLayout);
		destroy(m_bg_set_layout, vkDestroyDescriptorSetLayout);
		destroy(m_ui_set_layout, vkDestroyDescriptorSetLayout);
		destroy(m_sampler, vkDestroySampler);
		destroy(m_pool, vkDestroyDescriptorPool);
		destroy(m_pass, vkDestroyRenderPass);

		m_dev = VK_NULL_HANDLE;
		m_ready = false;
		m_last_submitted = -1;
		m_slot_ready = false;
	}

	texture* renderer::create_texture(uint32_t w, uint32_t h, VkFormat format, const void* pixels)
	{
		texture* t = new texture();
		t->width = w;
		t->height = h;
		t->format = format;

		VkImageCreateInfo info{};
		info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		info.imageType = VK_IMAGE_TYPE_2D;
		info.format = format;
		info.extent = {w, h, 1};
		info.mipLevels = 1;
		info.arrayLayers = 1;
		info.samples = VK_SAMPLE_COUNT_1_BIT;
		info.tiling = VK_IMAGE_TILING_OPTIMAL;
		info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
		info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

		VkResult r = vkCreateImage(m_dev, &info, nullptr, &t->image);

		if (r == VK_SUCCESS)
		{
			VkMemoryRequirements req{};
			vkGetImageMemoryRequirements(m_dev, t->image, &req);
			uint32_t type = find_memory(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

			if (type == UINT32_MAX)
			{
				type = find_memory(req.memoryTypeBits, 0);
			}

			VkMemoryAllocateInfo alloc{};
			alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
			alloc.allocationSize = req.size;
			alloc.memoryTypeIndex = type;
			r = type == UINT32_MAX ? VK_ERROR_OUT_OF_DEVICE_MEMORY : vkAllocateMemory(m_dev, &alloc, nullptr, &t->memory);
		}

		if (r == VK_SUCCESS)
		{
			r = vkBindImageMemory(m_dev, t->image, t->memory, 0);
		}

		if (r == VK_SUCCESS)
		{
			VkImageViewCreateInfo view_info{};
			view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
			view_info.image = t->image;
			view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
			view_info.format = format;
			view_info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
			r = vkCreateImageView(m_dev, &view_info, nullptr, &t->view);
		}

		if (r == VK_SUCCESS)
		{
			VkDescriptorSetAllocateInfo set_info{};
			set_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
			set_info.descriptorPool = m_pool;
			set_info.descriptorSetCount = 1;
			set_info.pSetLayouts = &m_ui_set_layout;
			r = vkAllocateDescriptorSets(m_dev, &set_info, &t->set);
		}

		if (r != VK_SUCCESS)
		{
			fail("creating a texture", r);
			free_texture(t);
			return nullptr;
		}

		VkDescriptorImageInfo image_info{m_sampler, t->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
		VkWriteDescriptorSet write{};
		write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		write.dstSet = t->set;
		write.dstBinding = 0;
		write.descriptorCount = 1;
		write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		write.pImageInfo = &image_info;
		vkUpdateDescriptorSets(m_dev, 1, &write, 0, nullptr);

		update_texture(t, pixels, w, h);
		return t->image ? t : nullptr;
	}

	void renderer::update_texture(texture* t, const void* pixels, uint32_t w, uint32_t h)
	{
		if (!pixels)
		{
			return;
		}

		const VkDeviceSize bytes = static_cast<VkDeviceSize>(w) * h * bytes_per_pixel(t->format);
		upload u{};
		u.tex = t;
		u.width = w;
		u.height = h;

		if (!create_buffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, u.staging))
		{
			return;
		}

		std::memcpy(u.staging.mapped, pixels, static_cast<size_t>(bytes));
		m_pending.push_back(u);
	}

	void renderer::destroy_texture(texture* t)
	{
		if (!t)
		{
			return;
		}

		for (auto it = m_pending.begin(); it != m_pending.end();)
		{
			if (it->tex == t)
			{
				destroy_buffer(it->staging);
				it = m_pending.erase(it);
			}
			else
			{
				++it;
			}
		}

		if (m_last_submitted < 0)
		{
			free_texture(t);
		}
		else
		{
			m_slots[m_last_submitted].dead_textures.push_back(t);
		}
	}

	bool renderer::begin_frame(uint32_t& out_slot)
	{
		slot& s = m_slots[m_slot];

		if (!m_slot_ready)
		{
			if (s.submitted)
			{
				const VkResult r = vkWaitForFences(m_dev, 1, &s.fence, VK_TRUE, 5'000'000'000ull);

				if (r != VK_SUCCESS)
				{
					return fail("waiting for a frame's fence", r);
				}

				s.submitted = false;
			}

			reclaim(s);
			m_slot_ready = true;
		}

		out_slot = m_slot;
		return true;
	}

	bool renderer::ensure_vertex_space(slot& s, VkDeviceSize bytes)
	{
		if (s.vertices.handle && s.vertices.size >= bytes)
		{
			return true;
		}

		VkDeviceSize size = std::max<VkDeviceSize>(1 << 20, s.vertices.size);

		while (size < bytes)
		{
			size *= 2;
		}

		if (s.vertices.handle)
		{
			s.dead_buffers.push_back(s.vertices);
			s.vertices = buffer{};
		}

		return create_buffer(size, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, s.vertices);
	}

	bool renderer::render(const frame& f, uint32_t image_index, VkSemaphore wait, VkSemaphore signal)
	{
		if (!m_ready || image_index >= m_framebuffers.size())
		{
			m_error = "the renderer is not ready, or the image index is out of range";
			return false;
		}

		uint32_t slot_index = 0;

		if (!begin_frame(slot_index))
		{
			return false;
		}

		slot& s = m_slots[slot_index];

		// The text atlas's picture: created with the first frame, brought up to date when glyphs were added.
		if (f.atlas)
		{
			if (!m_atlas)
			{
				m_atlas = create_texture(static_cast<uint32_t>(f.atlas->width()), static_cast<uint32_t>(f.atlas->height()), VK_FORMAT_R8_UNORM, f.atlas->pixels());
				f.atlas->take_dirty();
			}
			else if (f.atlas->take_dirty())
			{
				update_texture(m_atlas, f.atlas->pixels(), static_cast<uint32_t>(f.atlas->width()), static_cast<uint32_t>(f.atlas->height()));
			}
		}

		if (!m_atlas)
		{
			m_error = "no text atlas";
			return false;
		}

		// The interface's vertices.
		const std::vector<vertex>* vertices = f.ui ? &f.ui->vertices() : nullptr;
		const VkDeviceSize vertex_bytes = vertices ? vertices->size() * sizeof(vertex) : 0;

		if (vertex_bytes && !ensure_vertex_space(s, vertex_bytes))
		{
			return false;
		}

		if (vertex_bytes)
		{
			std::memcpy(s.vertices.mapped, vertices->data(), static_cast<size_t>(vertex_bytes));
		}

		// The background's set: the four pictures.
		const texture* bg_textures[4] = {f.bg.a_sharp ? f.bg.a_sharp : m_black, f.bg.a_blur ? f.bg.a_blur : m_black, f.bg.b_sharp ? f.bg.b_sharp : m_black,
			f.bg.b_blur ? f.bg.b_blur : m_black};

		if (std::memcmp(bg_textures, s.bg_bound, sizeof(bg_textures)) != 0)
		{
			VkDescriptorImageInfo images[4];
			VkWriteDescriptorSet writes[4]{};

			for (uint32_t i = 0; i < 4; i++)
			{
				images[i] = {m_sampler, bg_textures[i]->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
				writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
				writes[i].dstSet = s.bg_set;
				writes[i].dstBinding = i;
				writes[i].descriptorCount = 1;
				writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
				writes[i].pImageInfo = &images[i];
			}

			vkUpdateDescriptorSets(m_dev, 4, writes, 0, nullptr);
			std::memcpy(s.bg_bound, bg_textures, sizeof(bg_textures));
		}

		// Record.
		VkResult r = vkResetCommandBuffer(s.cmd, 0);

		if (r != VK_SUCCESS)
		{
			return fail("vkResetCommandBuffer", r);
		}

		VkCommandBufferBeginInfo begin{};
		begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
		begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		r = vkBeginCommandBuffer(s.cmd, &begin);

		if (r != VK_SUCCESS)
		{
			return fail("vkBeginCommandBuffer", r);
		}

		// The pictures made or changed since the last frame.
		for (upload& u : m_pending)
		{
			const bool first = u.tex->layout == VK_IMAGE_LAYOUT_UNDEFINED;
			barrier(s.cmd, u.tex->image, u.tex->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, first ? 0 : VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
				first ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

			VkBufferImageCopy copy{};
			copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
			copy.imageExtent = {u.width, u.height, 1};
			vkCmdCopyBufferToImage(s.cmd, u.staging.handle, u.tex->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);

			barrier(s.cmd, u.tex->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
				VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
			u.tex->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			s.dead_buffers.push_back(u.staging);
		}

		m_pending.clear();

		VkRenderPassBeginInfo pass_info{};
		pass_info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
		pass_info.renderPass = m_pass;
		pass_info.framebuffer = m_framebuffers[image_index];
		pass_info.renderArea = {{0, 0}, {m_width, m_height}};
		vkCmdBeginRenderPass(s.cmd, &pass_info, VK_SUBPASS_CONTENTS_INLINE);

		const VkViewport viewport{0.0f, 0.0f, static_cast<float>(m_width), static_cast<float>(m_height), 0.0f, 1.0f};
		const VkRect2D full{{0, 0}, {m_width, m_height}};
		vkCmdSetViewport(s.cmd, 0, 1, &viewport);
		vkCmdSetScissor(s.cmd, 0, 1, &full);

		const float srgb = is_srgb(m_format) ? 1.0f : 0.0f;
		const float screen[4] = {static_cast<float>(m_width), static_cast<float>(m_height), 1.0f / m_width, 1.0f / m_height};

		{
			bg_push push{};
			std::memcpy(push.screen, screen, sizeof(screen));
			std::memcpy(push.a_xf, f.bg.a_xf, sizeof(push.a_xf));
			std::memcpy(push.b_xf, f.bg.b_xf, sizeof(push.b_xf));
			push.mixp[0] = f.bg.mix_b;
			push.mixp[1] = f.bg.blur;
			push.mixp[2] = f.bg.exposure;
			push.mixp[3] = f.bg.saturation;
			std::memcpy(push.accent, f.bg.accent, sizeof(push.accent));
			std::memcpy(push.scrim, f.bg.scrim, sizeof(push.scrim));
			push.misc[0] = srgb;
			push.misc[1] = f.bg.dim;
			push.misc[2] = f.bg.time;
			push.misc[3] = f.bg.glow_y;
			std::memcpy(push.theme, f.bg.theme, sizeof(push.theme));

			vkCmdBindPipeline(s.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_bg);
			vkCmdBindDescriptorSets(s.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_bg_layout, 0, 1, &s.bg_set, 0, nullptr);
			vkCmdPushConstants(s.cmd, m_bg_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
			vkCmdDraw(s.cmd, 3, 1, 0, 0);
		}

		if (vertex_bytes)
		{
			ui_push push{};
			std::memcpy(push.screen, screen, sizeof(screen));
			push.flags[0] = srgb;

			vkCmdBindPipeline(s.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_ui);
			vkCmdPushConstants(s.cmd, m_ui_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);

			const VkDeviceSize offset = 0;
			vkCmdBindVertexBuffers(s.cmd, 0, 1, &s.vertices.handle, &offset);

			VkDescriptorSet bound = VK_NULL_HANDLE;
			bool scissored = false;

			for (const batch& b : f.ui->batches())
			{
				if (!b.count)
				{
					continue;
				}

				const texture* t = b.tex ? b.tex : m_atlas;

				if (t->set != bound)
				{
					vkCmdBindDescriptorSets(s.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_ui_layout, 0, 1, &t->set, 0, nullptr);
					bound = t->set;
				}

				if (b.clip)
				{
					const int x0 = std::clamp(b.clip_x, 0, static_cast<int>(m_width));
					const int y0 = std::clamp(b.clip_y, 0, static_cast<int>(m_height));
					const int x1 = std::clamp(b.clip_x + b.clip_w, 0, static_cast<int>(m_width));
					const int y1 = std::clamp(b.clip_y + b.clip_h, 0, static_cast<int>(m_height));
					const VkRect2D scissor{{x0, y0}, {static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0)}};
					vkCmdSetScissor(s.cmd, 0, 1, &scissor);
					scissored = true;
				}
				else if (scissored)
				{
					vkCmdSetScissor(s.cmd, 0, 1, &full);
					scissored = false;
				}

				vkCmdDraw(s.cmd, b.count, 1, b.first, 0);
			}
		}

		vkCmdEndRenderPass(s.cmd);
		r = vkEndCommandBuffer(s.cmd);

		if (r != VK_SUCCESS)
		{
			return fail("vkEndCommandBuffer", r);
		}

		const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		VkSubmitInfo submit{};
		submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		submit.waitSemaphoreCount = wait ? 1 : 0;
		submit.pWaitSemaphores = &wait;
		submit.pWaitDstStageMask = &wait_stage;
		submit.commandBufferCount = 1;
		submit.pCommandBuffers = &s.cmd;
		submit.signalSemaphoreCount = signal ? 1 : 0;
		submit.pSignalSemaphores = &signal;

		vkResetFences(m_dev, 1, &s.fence);
		r = vkQueueSubmit(m_queue, 1, &submit, s.fence);

		if (r != VK_SUCCESS)
		{
			return fail("vkQueueSubmit", r);
		}

		s.submitted = true;
		m_last_submitted = static_cast<int>(slot_index);
		m_slot = (m_slot + 1) % k_slots;
		m_slot_ready = false;
		return true;
	}

	bool renderer::read_pixels(uint32_t image_index, std::vector<uint8_t>& rgba)
	{
		if (!m_ready || image_index >= m_images.size())
		{
			m_error = "the renderer is not ready, or the image index is out of range";
			return false;
		}

		vkDeviceWaitIdle(m_dev);

		buffer readback;
		const VkDeviceSize bytes = static_cast<VkDeviceSize>(m_width) * m_height * 4;

		if (!create_buffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, readback))
		{
			return false;
		}

		VkCommandBuffer cmd = VK_NULL_HANDLE;
		VkCommandBufferAllocateInfo alloc{};
		alloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		alloc.commandPool = m_cmd_pool;
		alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		alloc.commandBufferCount = 1;
		VkResult r = vkAllocateCommandBuffers(m_dev, &alloc, &cmd);

		if (r != VK_SUCCESS)
		{
			destroy_buffer(readback);
			return fail("vkAllocateCommandBuffers (readback)", r);
		}

		VkCommandBufferBeginInfo begin{};
		begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
		begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		vkBeginCommandBuffer(cmd, &begin);
		barrier(cmd, m_images[image_index], m_final_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
			VK_PIPELINE_STAGE_TRANSFER_BIT);

		VkBufferImageCopy copy{};
		copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
		copy.imageExtent = {m_width, m_height, 1};
		vkCmdCopyImageToBuffer(cmd, m_images[image_index], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.handle, 1, &copy);
		barrier(cmd, m_images[image_index], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, m_final_layout, VK_ACCESS_TRANSFER_READ_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
		vkEndCommandBuffer(cmd);

		VkFence fence = VK_NULL_HANDLE;
		VkFenceCreateInfo fence_info{};
		fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
		vkCreateFence(m_dev, &fence_info, nullptr, &fence);

		VkSubmitInfo submit{};
		submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		submit.commandBufferCount = 1;
		submit.pCommandBuffers = &cmd;
		r = vkQueueSubmit(m_queue, 1, &submit, fence);

		if (r == VK_SUCCESS)
		{
			r = vkWaitForFences(m_dev, 1, &fence, VK_TRUE, 10'000'000'000ull);
		}

		vkDestroyFence(m_dev, fence, nullptr);
		vkFreeCommandBuffers(m_dev, m_cmd_pool, 1, &cmd);

		if (r != VK_SUCCESS)
		{
			destroy_buffer(readback);
			return fail("reading the image back", r);
		}

		rgba.resize(static_cast<size_t>(bytes));
		std::memcpy(rgba.data(), readback.mapped, static_cast<size_t>(bytes));
		destroy_buffer(readback);

		if (m_format == VK_FORMAT_B8G8R8A8_UNORM || m_format == VK_FORMAT_B8G8R8A8_SRGB)
		{
			for (size_t i = 0; i < rgba.size(); i += 4)
			{
				std::swap(rgba[i], rgba[i + 2]);
			}
		}

		return true;
	}

	void renderer::wait_idle()
	{
		if (m_dev)
		{
			vkDeviceWaitIdle(m_dev);
		}
	}
}
