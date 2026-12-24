// RPCS3-PS5 launcher ("the shelf"): the Vulkan renderer. One render pass a frame straight into the display's image: the
// background (a full-screen triangle, shaders/bg.frag), then the interface's vertices in batches (shaders/ui.frag).
//
// It is given a device and the images to draw into by whoever owns them (the console's swapchain over VideoOut, or offscreen
// images in the preview tool), calls Vulkan by name (on the console those names are the jump stubs of
// ps5/video/vk_entry_points.cpp), and asks nothing the driver of the console does not do: classic render passes, no mip chains,
// 16-byte-aligned push constants of at most 128 bytes.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "shelf_paint.h"

#include <vulkan/vulkan.h>

#include <string>
#include <vector>

namespace shelf
{
	struct texture
	{
		VkImage image = VK_NULL_HANDLE;
		VkDeviceMemory memory = VK_NULL_HANDLE;
		VkImageView view = VK_NULL_HANDLE;
		VkDescriptorSet set = VK_NULL_HANDLE; // the UI pipeline's descriptor set for it
		VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
		VkFormat format = VK_FORMAT_UNDEFINED;
		uint32_t width = 0;
		uint32_t height = 0;
	};

	// The background of one frame (see shaders/bg.frag for what each does).
	struct background
	{
		const texture* a_sharp = nullptr;
		const texture* a_blur = nullptr;
		const texture* b_sharp = nullptr;
		const texture* b_blur = nullptr;
		float a_xf[4] = {1, 1, 0, 0};
		float b_xf[4] = {1, 1, 0, 0};
		float mix_b = 0.0f;
		float blur = 0.0f;
		float exposure = 0.85f;
		float saturation = 0.9f;
		float accent[4] = {0.3f, 0.4f, 0.9f, 0.2f};
		float scrim[4] = {0.8f, 0.85f, 0.5f, 0.35f}; // left, bottom, top, vignette
		float dim = 0.0f;
		float time = 0.0f;
		float glow_y = 0.85f;
		// The XMB's background (2026-10-17): rgb = the theme's colour at the middle of the screen, w = 1 to draw it instead of the art
		// (accent is then the wave's colour and strength, scrim[0] how much of the game's picture shows, time the wave's clock).
		float theme[4] = {0.0f, 0.0f, 0.0f, 0.0f};
	};

	struct frame
	{
		background bg;
		const painter* ui = nullptr;
		text_atlas* atlas = nullptr; // its image is brought up to date before the frame is drawn
	};

	struct render_target
	{
		VkPhysicalDevice physical_device = VK_NULL_HANDLE;
		VkDevice device = VK_NULL_HANDLE;
		uint32_t queue_family = 0;
		VkQueue queue = VK_NULL_HANDLE;
		uint32_t width = 0;
		uint32_t height = 0;
		VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
		std::vector<VkImage> images;                                     // the display's images (colour attachments)
		VkImageLayout final_layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;    // the layout each ends its frame in
	};

	class renderer
	{
	public:
		~renderer() { shutdown(); }

		bool init(const render_target& target);
		void shutdown();

		// An RGBA8 (4 bytes a pixel) or R8 (1 byte a pixel) picture; it is copied to the GPU with the next frame.
		texture* create_texture(uint32_t w, uint32_t h, VkFormat format, const void* pixels);

		// Frees it once the GPU is done with it.
		void destroy_texture(texture* t);

		// Waits until the resources of the frame that render() will draw next are free (its command buffer, and the acquire
		// semaphore the caller pairs with the slot), and returns that frame's slot (0 to slot_count() - 1).
		bool begin_frame(uint32_t& slot);
		uint32_t slot_count() const { return k_slots; }

		// Draws a frame into image `image_index`, waiting for `wait` (the acquire's semaphore, may be null) and signalling `signal`
		// (may be null). False on a Vulkan error (error() says which).
		bool render(const frame& f, uint32_t image_index, VkSemaphore wait, VkSemaphore signal);

		// The image as RGBA8 rows (its format must be R8G8B8A8 or B8G8R8A8, and the image a transfer source). Waits for the GPU.
		bool read_pixels(uint32_t image_index, std::vector<uint8_t>& rgba);

		void wait_idle();
		const std::string& error() const { return m_error; }
		uint32_t width() const { return m_width; }
		uint32_t height() const { return m_height; }

	private:
		static constexpr uint32_t k_slots = 2;
		static constexpr uint32_t k_max_sets = 2048;

		struct buffer
		{
			VkBuffer handle = VK_NULL_HANDLE;
			VkDeviceMemory memory = VK_NULL_HANDLE;
			void* mapped = nullptr;
			VkDeviceSize size = 0;
		};

		struct upload
		{
			texture* tex;
			buffer staging;
			uint32_t width, height;
		};

		struct slot
		{
			VkCommandBuffer cmd = VK_NULL_HANDLE;
			VkFence fence = VK_NULL_HANDLE;
			buffer vertices;
			VkDescriptorSet bg_set = VK_NULL_HANDLE;
			const texture* bg_bound[4] = {nullptr, nullptr, nullptr, nullptr};
			std::vector<buffer> dead_buffers;
			std::vector<texture*> dead_textures;
			bool submitted = false;
		};

		bool fail(const char* what, VkResult r);
		uint32_t find_memory(uint32_t type_bits, VkMemoryPropertyFlags want) const;
		bool create_buffer(VkDeviceSize size, VkBufferUsageFlags usage, buffer& out);
		void destroy_buffer(buffer& b);
		bool create_pipelines();
		VkShaderModule make_module(const uint32_t* words, size_t bytes);
		void reclaim(slot& s);
		void free_texture(texture* t);
		void barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags src_access, VkAccessFlags dst_access,
			VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage);
		void update_texture(texture* t, const void* pixels, uint32_t w, uint32_t h);
		bool ensure_vertex_space(slot& s, VkDeviceSize bytes);

		VkPhysicalDevice m_pd = VK_NULL_HANDLE;
		VkDevice m_dev = VK_NULL_HANDLE;
		VkQueue m_queue = VK_NULL_HANDLE;
		uint32_t m_queue_family = 0;
		VkPhysicalDeviceMemoryProperties m_mem{};
		uint32_t m_width = 0;
		uint32_t m_height = 0;
		VkFormat m_format = VK_FORMAT_UNDEFINED;
		VkImageLayout m_final_layout = VK_IMAGE_LAYOUT_UNDEFINED;
		std::vector<VkImage> m_images;
		std::vector<VkImageView> m_views;
		std::vector<VkFramebuffer> m_framebuffers;

		VkRenderPass m_pass = VK_NULL_HANDLE;
		VkDescriptorSetLayout m_ui_set_layout = VK_NULL_HANDLE;
		VkDescriptorSetLayout m_bg_set_layout = VK_NULL_HANDLE;
		VkPipelineLayout m_ui_layout = VK_NULL_HANDLE;
		VkPipelineLayout m_bg_layout = VK_NULL_HANDLE;
		VkDescriptorPool m_pool = VK_NULL_HANDLE;
		VkSampler m_sampler = VK_NULL_HANDLE;
		VkPipeline m_bg = VK_NULL_HANDLE;
		VkPipeline m_ui = VK_NULL_HANDLE;

		texture* m_black = nullptr;
		texture* m_atlas = nullptr;

		VkCommandPool m_cmd_pool = VK_NULL_HANDLE;
		slot m_slots[k_slots];
		uint32_t m_slot = 0;
		bool m_slot_ready = false;
		int m_last_submitted = -1;
		std::vector<upload> m_pending;
		std::string m_error;
		bool m_ready = false;
	};
}
