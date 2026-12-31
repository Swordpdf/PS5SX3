#include "stdafx.h"
#ifdef RPCS3_PLATFORM_PS5
#include "ps5/platform/ps5_frameprof.h"
#include "ps5/video/ps5_rsx_memory.h" // TB6: the pipelines, counted
#include "ps5/video/ps5_rsx_time.h"
#endif
#include "VKProgramPipeline.h"
#include "VKResourceManager.h"
#include "vkutils/descriptors.h"
#include "vkutils/device.h"
#include "vkutils/image.h"
#include "vkutils/sampler.h"

#include "../Program/SPIRVCommon.h"

#ifdef RPCS3_PLATFORM_PS5
#include <mutex>
#include <unordered_set>
#endif

namespace vk
{
	namespace glsl
	{
		using namespace ::glsl;

#ifdef RPCS3_PLATFORM_PS5
		// TB19.4: the descriptor pools that can be trimmed (ps5_trim_descriptor_pools, at the end of this file).
		//
		// Every program has a vertex and a fragment descriptor table, and a table makes its own descriptor pool at its first commit
		// (create_descriptor_pool, at least one RADV pool with its own memory) and keeps it, with the staging arrays of its descriptor set
		// (17.5 KiB, vkutils/descriptors.h), until the program is destroyed: in practice when the game ends. In the TB19 reports the
		// session CSVs' desc_subpools grew in 710 of 994 games by more than 1,000 an hour (the median game 2,900 an hour): every pipeline a
		// game had drawn with kept its pool. Spider-Man: Edge of Time (BLUS30760, a tester's TB19.1 and TB19.3 sessions) reached 20,000 to
		// 32,000 pools after 40 to 90 minutes with 45,000 pipelines cached, the driver's memory (radv_mib) grew from 0.7 to 5.7 GB, the
		// descriptor staging to 500 MB, and the largest free block of direct memory fell from 9.9 GB to 0.4 GB: "the longer you play, the
		// worse it gets". Upstream RPCS3 has the same design (one pool a pipeline, #18094 is this game crashing after 15 to 18 minutes).
		//
		// A table that has not committed for s_ps5_trim_idle trim clock ticks (flips) gives its pool to the garbage collector (destroyed
		// once the GPU work of the current event has completed; nothing of a table idle for that long is still in flight) and frees its
		// staging arrays; its next commit makes a new pool and writes every slot again, the path of a table's first commit.
		static std::mutex s_ps5_tables_lock;
		static std::unordered_set<descriptor_table_t*> s_ps5_tables;  // tables that own a pool
		static atomic_t<u64> s_ps5_trim_clock = 1;                    // flips seen
		static constexpr u64 s_ps5_trim_idle = 900;                   // 15 s at 60 flips a second, 30 s at 30
		static constexpr u64 s_ps5_trim_every = 120;                  // one pass every 120 flips
#endif

		bool operator == (const descriptor_slot_t& a, const VkDescriptorImageInfoEx& b)
		{
			const auto ptr = std::get_if<VkDescriptorImageInfoEx>(&a);
			return !!ptr &&
				ptr->resourceId == b.resourceId &&
				ptr->imageView == b.imageView &&
				ptr->sampler == b.sampler &&
				ptr->imageLayout == b.imageLayout;
		}

		bool operator == (const descriptor_slot_t& a, const VkDescriptorBufferInfoEx& b)
		{
			const auto ptr = std::get_if<VkDescriptorBufferInfoEx>(&a);
			return !!ptr &&
				ptr->resourceId == b.resourceId &&
				ptr->buffer == b.buffer &&
				ptr->offset == b.offset &&
				ptr->range == b.range;
		}

		bool operator == (const descriptor_slot_t& a, const VkDescriptorBufferViewEx& b)
		{
			const auto ptr = std::get_if<VkDescriptorBufferViewEx>(&a);
			return !!ptr && ptr->resourceId == b.resourceId;
		}

		bool operator == (const descriptor_slot_t& a, const std::span<const VkDescriptorImageInfoEx>& b)
		{
			const auto ptr = std::get_if<descriptor_image_array_t>(&a);
			return !!ptr && ptr->size() == b.size() && !std::memcmp(ptr->data(), b.data(), b.size_bytes());
		}

		VkDescriptorType to_descriptor_type(program_input_type type)
		{
			switch (type)
			{
			case input_type_uniform_buffer:
				return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
			case input_type_texel_buffer:
				return VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
			case input_type_texture:
				return VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			case input_type_storage_buffer:
				return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
			case input_type_storage_texture:
				return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
			case input_type_attachment:
				return VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
			default:
				fmt::throw_exception("Unexpected program input type %d", static_cast<int>(type));
			}
		}

		VkShaderStageFlags to_shader_stage_flags(::glsl::program_domain domain)
		{
			switch (domain)
			{
			case glsl_vertex_program:
				return VK_SHADER_STAGE_VERTEX_BIT;
			case glsl_fragment_program:
				return VK_SHADER_STAGE_FRAGMENT_BIT;
			case glsl_compute_program:
				return VK_SHADER_STAGE_COMPUTE_BIT;
			default:
				fmt::throw_exception("Unexpected domain %d", static_cast<int>(domain));
			}
		}

		const char* to_string(::glsl::program_domain domain)
		{
			switch (domain)
			{
			case glsl_vertex_program:
				return "vertex";
			case glsl_fragment_program:
				return "fragment";
			case glsl_compute_program:
				return "compute";
			default:
				fmt::throw_exception("Unexpected domain %d", static_cast<int>(domain));
			}
		}

		void shader::create(::glsl::program_domain domain, const std::string& source)
		{
			type     = domain;
			m_source = source;
		}

		VkShaderModule shader::compile()
		{
			ensure(m_handle == VK_NULL_HANDLE);

			if (!spirv::compile_glsl_to_spv(m_compiled, m_source, type, ::glsl::glsl_rules_vulkan))
			{
				rsx_log.notice("%s", m_source);
				fmt::throw_exception("Failed to compile %s shader", to_string(type));
			}

			VkShaderModuleCreateInfo vs_info;
			vs_info.codeSize = m_compiled.size() * sizeof(u32);
			vs_info.pNext    = nullptr;
			vs_info.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
			vs_info.pCode    = m_compiled.data();
			vs_info.flags    = 0;

			vkCreateShaderModule(*g_render_device, &vs_info, nullptr, &m_handle);

#ifdef RPCS3_PLATFORM_PS5
			// TB6 (the memory fix): the module keeps the driver's own copy of the SPIR-V, and nothing reads this shader's GLSL or SPIR-V again
			// (get_source() serves the shader log before compile(); get_compiled() has no caller): both go now rather than when the program cache
			// is destroyed at the game's end (tens of KiB a vertex or fragment program, in the title heap).
			std::string().swap(m_source);
			std::vector<u32>().swap(m_compiled);
#endif

			return m_handle;
		}

		void shader::destroy()
		{
			m_source.clear();
			m_compiled.clear();

			if (m_handle)
			{
				vkDestroyShaderModule(*g_render_device, m_handle, nullptr);
				m_handle = nullptr;
			}
		}

		const std::string& shader::get_source() const
		{
			return m_source;
		}

		const std::vector<u32> shader::get_compiled() const
		{
			return m_compiled;
		}

		VkShaderModule shader::get_handle() const
		{
			return m_handle;
		}

		void program::init()
		{
			m_linked = false;
#ifdef RPCS3_PLATFORM_PS5
			// TB6 (ps5/video/ps5_rsx_memory.h): both constructors come here once; the destructor takes it off.
			ps5::rsxmem::g_counters.pipelines.fetch_add(1, std::memory_order_relaxed);
			ps5::rsxmem::g_counters.pipelines_made.fetch_add(1, std::memory_order_relaxed);
#endif
		}

		program::program(VkDevice dev, const VkGraphicsPipelineCreateInfo& create_info, const std::vector<program_input> &vertex_inputs, const std::vector<program_input>& fragment_inputs)
			: m_device(dev), m_info(create_info)
		{
			init();

			load_uniforms(vertex_inputs);
			load_uniforms(fragment_inputs);
		}

		program::program(VkDevice dev, const VkComputePipelineCreateInfo& create_info, const std::vector<program_input>& compute_inputs)
			: m_device(dev), m_info(create_info)
		{
			init();

			load_uniforms(compute_inputs);
		}

		program::~program()
		{
#ifdef RPCS3_PLATFORM_PS5
			ps5::rsxmem::g_counters.pipelines.fetch_sub(1, std::memory_order_relaxed); // TB6
#endif
			vkDestroyPipeline(m_device, m_pipeline, nullptr);

			if (m_pipeline_layout)
			{
				vkDestroyPipelineLayout(m_device, m_pipeline_layout, nullptr);

				for (auto& set : m_sets)
				{
					set.destroy();
				}
			}
		}

		program& program::load_uniforms(const std::vector<program_input>& inputs)
		{
			ensure(!m_linked); // "Cannot change uniforms in already linked program!"

			for (auto &item : inputs)
			{
				ensure(item.set < binding_set_index_max_enum);                         // Ensure we have a valid set id
				ensure(item.location < 128u || item.type == input_type_push_constant); // Arbitrary limit but useful to catch possibly uninitialized values
				m_sets[item.set].m_inputs[item.type].push_back(item);
			}

			return *this;
		}

		program& program::link(VkPipelineCache pipeline_cache, bool separate_objects)
		{
			auto p_graphics_info = std::get_if<VkGraphicsPipelineCreateInfo>(&m_info);
			auto p_compute_info = !p_graphics_info ? std::get_if<VkComputePipelineCreateInfo>(&m_info) : nullptr;
			const bool is_graphics_pipe = p_graphics_info != nullptr;

			if (!is_graphics_pipe) [[ likely ]]
			{
				// We only support compute and graphics, so disable this for compute
				separate_objects = false;
			}

			if (!separate_objects)
			{
				// Collapse all sets into set 0 if validation passed
				auto& sink = m_sets[0];
				for (auto& set : m_sets)
				{
					if (&set == &sink)
					{
						continue;
					}

					for (auto& type_arr : set.m_inputs)
					{
						if (type_arr.empty())
						{
							continue;
						}

						auto type = type_arr.front().type;
						auto& dst = sink.m_inputs[type];
						dst.insert(dst.end(), type_arr.begin(), type_arr.end());

						// Clear
						type_arr.clear();
					}
				}

				sink.validate();
				sink.init(m_device);
			}
			else
			{
				for (auto& set : m_sets)
				{
					for (auto& type_arr : set.m_inputs)
					{
						if (type_arr.empty())
						{
							continue;
						}

						// Real set
						set.validate();
						set.init(m_device);
						break;
					}
				}
			}

			create_pipeline_layout();
			ensure(m_pipeline_layout);

#ifdef RPCS3_PLATFORM_PS5
			const u64 fp_start = ps5::frameprof::now(); // m57: a pipeline build is a shader compile (or a disk-cache hit)
			const ps5::rsxtime::scope ps5_time(ps5::rsxtime::part::shaders);
#endif
			if (is_graphics_pipe)
			{
				VkGraphicsPipelineCreateInfo create_info = *p_graphics_info;
				create_info.layout = m_pipeline_layout;
				CHECK_RESULT(vkCreateGraphicsPipelines(m_device, pipeline_cache, 1, &create_info, nullptr, &m_pipeline));
			}
			else
			{
				VkComputePipelineCreateInfo create_info = *p_compute_info;
				create_info.layout = m_pipeline_layout;
				CHECK_RESULT(vkCreateComputePipelines(m_device, pipeline_cache, 1, &create_info, nullptr, &m_pipeline));
			}
#ifdef RPCS3_PLATFORM_PS5
			ps5::frameprof::add_timed(ps5::frameprof::event::pipeline_build, fp_start);
#endif

			m_linked = true;
			return *this;
		}

		bool program::has_uniform(program_input_type type, std::string_view uniform_name)
		{
			for (auto& set : m_sets)
			{
				const auto& uniform = set.m_inputs[type];
				return std::any_of(uniform.cbegin(), uniform.cend(), [&uniform_name](const auto& u)
				{
					return u.name == uniform_name;
				});
			}

			return false;
		}

		std::pair<u32, u32> program::get_uniform_location(::glsl::program_domain domain, program_input_type type, std::string_view uniform_name)
		{
			for (unsigned i = 0; i < ::size32(m_sets); ++i)
			{
				const auto& type_arr = m_sets[i].m_inputs[type];
				const auto result = std::find_if(type_arr.cbegin(), type_arr.cend(), [&](const auto& u)
				{
					return u.domain == domain && u.name == uniform_name;
				});

				if (result != type_arr.end())
				{
					return { i, result->location };
				}
			}

			return { umax, umax };
		}

		void program::bind_uniform(const VkDescriptorImageInfoEx& image_descriptor, u32 set_id, u32 binding_point)
		{
			if (m_sets[set_id].m_descriptor_slots[binding_point] == image_descriptor)
			{
				return;
			}

			m_sets[set_id].notify_descriptor_slot_updated(binding_point, image_descriptor);
		}

		void program::bind_uniform(const VkDescriptorBufferInfoEx &buffer_descriptor, u32 set_id, u32 binding_point)
		{
			if (m_sets[set_id].m_descriptor_slots[binding_point] == buffer_descriptor)
			{
				return;
			}

			m_sets[set_id].notify_descriptor_slot_updated(binding_point, buffer_descriptor);
		}

		void program::bind_uniform(const VkDescriptorBufferViewEx& buffer_view, u32 set_id, u32 binding_point)
		{
			if (m_sets[set_id].m_descriptor_slots[binding_point] == buffer_view)
			{
				return;
			}

			m_sets[set_id].notify_descriptor_slot_updated(binding_point, buffer_view);
		}

		void program::bind_uniform_array(const std::span<const VkDescriptorImageInfoEx>& image_descriptors, u32 set_id, u32 binding_point)
		{
			if (m_sets[set_id].m_descriptor_slots[binding_point] == image_descriptors)
			{
				return;
			}

			m_sets[set_id].notify_descriptor_slot_updated(binding_point, image_descriptors);
		}

		void program::create_pipeline_layout()
		{
			ensure(!m_linked);
			ensure(m_pipeline_layout == VK_NULL_HANDLE);

			rsx::simple_array<VkPushConstantRange> push_constants{};
			rsx::simple_array<VkDescriptorSetLayout> set_layouts{};

			for (auto& set : m_sets)
			{
				if (!set.m_device)
				{
					continue;
				}

				set.create_descriptor_set_layout();
				set_layouts.push_back(set.m_descriptor_set_layout);

				for (const auto& input : set.m_inputs[input_type_push_constant])
				{
					const auto& range = input.as_push_constant();
					push_constants.push_back({
						.stageFlags = to_shader_stage_flags(input.domain),
						.offset = range.offset,
						.size = range.size
						});
				}
			}

			VkPipelineLayoutCreateInfo create_info
			{
				.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
				.flags = 0,
				.setLayoutCount = set_layouts.size(),
				.pSetLayouts = set_layouts.data(),
				.pushConstantRangeCount = push_constants.size(),
				.pPushConstantRanges = push_constants.data()
			};
			CHECK_RESULT(vkCreatePipelineLayout(m_device, &create_info, nullptr, &m_pipeline_layout));
		}

		program& program::bind(const vk::command_buffer& cmd, VkPipelineBindPoint bind_point)
		{
			VkDescriptorSet bind_sets[binding_set_index_max_enum];
			unsigned count = 0;

			for (auto& set : m_sets)
			{
				if (!set.m_device)
				{
					continue;
				}

				bind_sets[count++] = set.commit();   // Commit variable changes and return handle to the new set
			}

			cmd.bind_pipeline(m_pipeline, bind_point);
			cmd.bind_descriptor_sets({ bind_sets, count }, bind_point, m_pipeline_layout);
			return *this;
		}

#ifdef RPCS3_PLATFORM_PS5
		program& program::ps5_bind_draw(const vk::command_buffer& cmd)
		{
			// ps5sx3-tod-desc "dcache": bind() with the sets through ps5_commit_reusing (only the game's draws come here: VKDraw.cpp, whose
			// command buffers all go through VKGSRender::close_and_submit_command_buffer, which counts the submits).
			VkDescriptorSet bind_sets[binding_set_index_max_enum];
			unsigned count = 0;

			for (u32 index = 0; index < m_sets.size(); ++index)
			{
				auto& set = m_sets[index];

				if (!set.m_device)
				{
					continue;
				}

				bind_sets[count++] = set.ps5_commit_reusing(index == binding_set_index_fragment ? 1 : 0);
			}

			cmd.bind_pipeline(m_pipeline, VK_PIPELINE_BIND_POINT_GRAPHICS);
			cmd.bind_descriptor_sets({ bind_sets, count }, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeline_layout);
			return *this;
		}
#endif

		void descriptor_table_t::destroy()
		{
			if (!m_device)
			{
				return;
			}

			if (m_descriptor_set_layout)
			{
				vkDestroyDescriptorSetLayout(m_device, m_descriptor_set_layout, nullptr);
			}

#ifdef RPCS3_PLATFORM_PS5
			{
				// TB19.4: out of the trim list before the pool goes (a trim pass on the RSX thread holds the lock while it touches a table)
				std::lock_guard lock(s_ps5_tables_lock);
				s_ps5_tables.erase(this);
			}

			m_ps5_sets.release(); // ps5sx3-tod-desc: its sets go with the pool
#endif

			if (m_descriptor_pool)
			{
				m_descriptor_pool->destroy();
				m_descriptor_pool.reset();
			}

			m_device = VK_NULL_HANDLE;
		}

		void descriptor_table_t::init(VkDevice dev)
		{
			m_device = dev;

			size_t bind_slots_count = 0;
			for (auto& type_arr : m_inputs)
			{
				if (type_arr.empty() || type_arr.front().type == input_type_push_constant)
				{
					continue;
				}

				bind_slots_count += type_arr.size();
			}

			m_descriptor_slots.resize(bind_slots_count);
			std::fill(m_descriptor_slots.begin(), m_descriptor_slots.end(), descriptor_slot_t{});

			m_descriptors_dirty.resize(bind_slots_count);
			std::fill(m_descriptors_dirty.begin(), m_descriptors_dirty.end(), false);
		}

		VkDescriptorSet descriptor_table_t::allocate_descriptor_set()
		{
			if (!m_descriptor_pool)
			{
				create_descriptor_pool();
			}

			return m_descriptor_pool->allocate(m_descriptor_set_layout);
		}

		void descriptor_table_t::create_descriptor_template()
		{
			auto push_descriptor_slot = [this](unsigned idx, VkWriteDescriptorSet& writer)
			{
				const auto& slot = m_descriptor_slots[idx];
				const VkDescriptorType type = m_descriptor_types[idx];

				writer.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
				writer.dstBinding = idx;
				writer.descriptorCount = 1;
				writer.descriptorType = type;

				if (auto ptr = std::get_if<VkDescriptorImageInfoEx>(&slot))
				{
					m_descriptor_set.push(*ptr, type, idx);
					return;
				}

				if (auto ptr = std::get_if<VkDescriptorBufferInfoEx>(&slot))
				{
					m_descriptor_set.push(*ptr, type, idx);
					return;
				}

				if (auto ptr = std::get_if<VkDescriptorBufferViewEx>(&slot))
				{
					m_descriptor_set.push(ptr->view, type, idx);
					return;
				}

				if (auto ptr = std::get_if<descriptor_image_array_t>(&slot))
				{
					// We need to convert the VkDescriptorImageInfoEx entries back to the native vulkan variants since we're going to be flushing an array with no stride check
					auto vk_data = ptr->map(FN(static_cast<VkDescriptorImageInfo>(x)));

					writer.descriptorCount = ptr->size();
					m_descriptor_set.push(vk_data.data(), vk_data.size(), type, idx);
					return;
				}

				fmt::throw_exception("Unexpected descriptor structure at index %u", idx);
			};

			m_descriptor_template_typemask = 0u;
			m_descriptor_template.clear();

			for (unsigned i = 0; i < m_descriptor_slots.size(); ++i)
			{
				m_descriptor_template_typemask |= (1u << static_cast<u32>(m_descriptor_types[i]));
				VkWriteDescriptorSet _template{};

				push_descriptor_slot(i, _template);
				m_descriptors_dirty[i] = false;
				m_descriptor_template.push_back(_template);
			}

			m_descriptor_template_cache_id = umax;
			ensure(m_descriptor_template.size() == m_descriptor_slots.size());
		}

		void descriptor_table_t::update_descriptor_template()
		{
			auto update_descriptor_slot = [this](unsigned idx)
			{
				const auto& slot = m_descriptor_slots[idx];

				if (auto ptr = std::get_if<VkDescriptorImageInfoEx>(&slot))
				{
					m_descriptor_template[idx].pImageInfo = m_descriptor_set.store(*ptr);
					return;
				}

				if (auto ptr = std::get_if<VkDescriptorBufferInfoEx>(&slot))
				{
					m_descriptor_template[idx].pBufferInfo = m_descriptor_set.store(*ptr);
					return;
				}

				if (auto ptr = std::get_if<VkDescriptorBufferViewEx>(&slot))
				{
					m_descriptor_template[idx].pTexelBufferView = m_descriptor_set.store(ptr->view);
					return;
				}

				if (auto ptr = std::get_if<descriptor_image_array_t>(&slot))
				{
					auto vk_data = ptr->map(FN(static_cast<VkDescriptorImageInfo>(x))); // This can be optimized to update only changed ids but this is an interpreter-only feature for now
					ensure(m_descriptor_template[idx].descriptorCount == ptr->size());
					m_descriptor_template[idx].pImageInfo = m_descriptor_set.store(vk_data);
					return;
				}

				fmt::throw_exception("Unexpected descriptor structure at index %u", idx);
			};

			{
				std::lock_guard lock(m_descriptor_set);
				const bool cache_is_valid = m_descriptor_template_cache_id == m_descriptor_set.cache_id();

				for (unsigned i = 0; i < m_descriptor_slots.size(); ++i)
				{
					m_descriptor_template[i].dstSet = m_descriptor_set.value();
					if (!m_descriptors_dirty[i] && cache_is_valid)
					{
						continue;
					}

					// Update
					update_descriptor_slot(i);
					m_descriptors_dirty[i] = false;
				}
			}

			// Push
			m_descriptor_set.push(m_descriptor_template, m_descriptor_template_typemask);
			m_descriptor_template_cache_id = m_descriptor_set.cache_id();
		}

		VkDescriptorSet descriptor_table_t::commit()
		{
#ifdef RPCS3_PLATFORM_PS5
			m_ps5_last_commit = s_ps5_trim_clock.load(); // TB19.4
#endif
			if (!m_descriptor_set)
			{
				m_any_descriptors_dirty = true;
				std::fill(m_descriptors_dirty.begin(), m_descriptors_dirty.end(), false);
			}

			// Check if we need to actually open a new set
			if (!m_any_descriptors_dirty)
			{
				return m_descriptor_set.value();
			}

			m_descriptor_set = allocate_descriptor_set();

#ifdef RPCS3_PLATFORM_PS5
			// TB6: the set's staging arrays are small now (vkutils/descriptors.h): room for this commit before it stores anything.
			m_descriptor_set.ps5_make_room(m_ps5_commit_entries);
#endif

			if (!m_descriptor_template.empty()) [[ likely ]]
			{
				// Run pointer updates. Optimized for cached back-to-back updates which are quite frequent.
				update_descriptor_template();
			}
			else
			{
				// Creating the template also seeds initial values
				create_descriptor_template();
			}

			m_descriptor_set.on_bind();
			m_any_descriptors_dirty = false;

			return m_descriptor_set.value();
		}

		void descriptor_table_t::create_descriptor_set_layout()
		{
			ensure(m_descriptor_set_layout == VK_NULL_HANDLE);

			rsx::simple_array<VkDescriptorSetLayoutBinding> bindings;
			bindings.reserve(16);

			m_descriptor_pool_sizes.clear();
			m_descriptor_pool_sizes.reserve(input_type_max_enum);

			std::unordered_map<u32, VkDescriptorType> descriptor_type_map;

			auto descriptor_count = [](std::string_view name) -> u32
			{
				const auto start = name.find_last_of("[");
				if (start == std::string::npos)
				{
					return 1;
				}

				const auto end = name.find_last_of("]");
				ensure(end != std::string::npos && start < end, "Invalid variable name");

				const std::string_view array_size = name.substr(start + 1, end - start - 1);
				if (const auto count = std::atoi(array_size.data());
					count > 0)
				{
					return count;
				}

				return 1;
			};

			for (const auto& type_arr : m_inputs)
			{
				if (type_arr.empty() || type_arr.front().type == input_type_push_constant)
				{
					continue;
				}

				VkDescriptorType type = to_descriptor_type(type_arr.front().type);
				m_descriptor_pool_sizes.push_back({ .type = type });

				for (const auto& input : type_arr)
				{
					VkDescriptorSetLayoutBinding binding
					{
						.binding = input.location,
						.descriptorType = type,
						.descriptorCount = descriptor_count(input.name),
						.stageFlags = to_shader_stage_flags(input.domain) | input.ex_stages
					};
					bindings.push_back(binding);

					descriptor_type_map[input.location] = type;
					m_descriptor_pool_sizes.back().descriptorCount += binding.descriptorCount;
				}
			}

#ifdef RPCS3_PLATFORM_PS5
			// TB6: a commit stores at most one entry per descriptor of the layout (an array binding, its count), in whichever staging array.
			m_ps5_commit_entries = 0;

			for (const auto& pool_size : m_descriptor_pool_sizes)
			{
				m_ps5_commit_entries += pool_size.descriptorCount;
			}
#endif

			m_descriptor_types.resize(::size32(m_descriptors_dirty));

			for (u32 i = 0; i < ::size32(m_descriptors_dirty); ++i)
			{
				if (descriptor_type_map.find(i) == descriptor_type_map.end())
				{
					fmt::throw_exception("Invalid input structure. Some input bindings were not declared!");
				}
				m_descriptor_types[i] = descriptor_type_map[i];
			}

			m_descriptor_set_layout = vk::descriptors::create_layout(bindings);
		}

		void descriptor_table_t::create_descriptor_pool()
		{
			m_descriptor_pool = std::make_unique<descriptor_pool>();
			m_descriptor_pool->create(*vk::g_render_device, m_descriptor_pool_sizes, 16u, 4096u);

#ifdef RPCS3_PLATFORM_PS5
			std::lock_guard lock(s_ps5_tables_lock); // TB19.4
			s_ps5_tables.insert(this);
#endif
		}

		void descriptor_table_t::validate() const
		{
			// Check for overlapping locations
			std::set<u32> taken_locations;

			for (auto& type_arr : m_inputs)
			{
				if (type_arr.empty() ||
					type_arr.front().type == input_type_push_constant)
				{
					continue;
				}

				for (const auto& input : type_arr)
				{
					ensure(taken_locations.find(input.location) == taken_locations.end(), "Overlapping input locations found.");
					taken_locations.insert(input.location);
				}
			}
		}

#ifdef RPCS3_PLATFORM_PS5
		// ps5sx3-tod-desc "dcache": a handle's bits for the slot hash (handles are pointers on 64-bit builds, integers elsewhere).
		template <typename T>
		static inline u64 ps5_handle_bits(T handle)
		{
			if constexpr (std::is_pointer_v<T>)
			{
				return reinterpret_cast<uptr>(handle);
			}
			else
			{
				return static_cast<u64>(handle);
			}
		}

		// A hash of every slot's fields that RPCS3's slot comparison (operator == above) looks at; `reusable` false for an image array
		// slot (the shader interpreter's), whose sets dcache leaves alone.
		static u64 ps5_slots_hash(const std::vector<descriptor_slot_t>& slots, bool& reusable)
		{
			u64 h = ps5::rsxfast::mix(0x2545f4914f6cdd1dull, slots.size());

			for (const auto& slot : slots)
			{
				if (const auto image = std::get_if<VkDescriptorImageInfoEx>(&slot))
				{
					h = ps5::rsxfast::mix(h, image->resourceId);
					h = ps5::rsxfast::mix(h, ps5_handle_bits(image->imageView));
					h = ps5::rsxfast::mix(h, ps5_handle_bits(image->sampler) ^ (static_cast<u64>(image->imageLayout) << 56));
				}
				else if (const auto buffer = std::get_if<VkDescriptorBufferInfoEx>(&slot))
				{
					h = ps5::rsxfast::mix(h, buffer->resourceId ^ ps5_handle_bits(buffer->buffer));
					h = ps5::rsxfast::mix(h, buffer->offset);
					h = ps5::rsxfast::mix(h, buffer->range);
				}
				else if (const auto view = std::get_if<VkDescriptorBufferViewEx>(&slot))
				{
					h = ps5::rsxfast::mix(h, view->resourceId);
				}
				else
				{
					reusable = false;
					return 0;
				}
			}

			return h;
		}

		// The slots of a remembered set against the table's: equal by RPCS3's own slot comparison, slot by slot.
		static bool ps5_same_slots(const std::vector<descriptor_slot_t>& kept, const std::vector<descriptor_slot_t>& now)
		{
			if (kept.size() != now.size())
			{
				return false;
			}

			for (usz i = 0; i < now.size(); ++i)
			{
				const bool same = std::visit([&](const auto& value) -> bool
				{
					using T = std::decay_t<decltype(value)>;

					if constexpr (std::is_same_v<T, descriptor_image_array_t>)
					{
						return false;
					}
					else
					{
						return kept[i] == value;
					}
				}, now[i]);

				if (!same)
				{
					return false;
				}
			}

			return true;
		}

		// Why a dcache lookup missed, against the set the table wrote last (`last`): counted in the fast paths' dc_miss for `kind`.
		static void ps5_count_miss(const std::vector<descriptor_slot_t>& last, const std::vector<descriptor_slot_t>& now, u32 kind)
		{
			if (last.size() != now.size())
			{
				return;
			}

			bool image = false, window = false, buffer = false, view = false;

			for (usz i = 0; i < now.size(); ++i)
			{
				const auto& was = last[i];
				const auto& is = now[i];

				if (was.index() != is.index())
				{
					buffer = true; // a slot of another kind: not expected, counted with "another buffer"
					continue;
				}

				if (const auto b = std::get_if<VkDescriptorBufferInfoEx>(&is))
				{
					const auto a = std::get_if<VkDescriptorBufferInfoEx>(&was);

					if (a->resourceId != b->resourceId || a->buffer != b->buffer)
					{
						buffer = true;
					}
					else if (a->offset != b->offset || a->range != b->range)
					{
						window = true;
					}
				}
				else if (const auto im = std::get_if<VkDescriptorImageInfoEx>(&is))
				{
					image = image || !(was == *im);
				}
				else if (const auto v = std::get_if<VkDescriptorBufferViewEx>(&is))
				{
					view = view || !(was == *v);
				}
			}

			auto& m = ps5::rsxfast::stats().dc_miss[kind & 1];

			if (!image && !window && !buffer && !view)
			{
				m.after_submit++;
				return;
			}

			m.image += image;
			m.window += window;
			m.window_only += window && !image && !buffer && !view;
			m.buffer += buffer;
			m.view += view;
		}

		VkDescriptorSet descriptor_table_t::ps5_commit_reusing(u32 kind)
		{
			// Nothing changed since the last commit: as commit() does it (the set bound stays).
			if (m_descriptor_set && !m_any_descriptors_dirty)
			{
				return commit();
			}

			bool reusable = true;
			const u64 hash = ps5_slots_hash(m_descriptor_slots, reusable);

			if (!reusable) [[unlikely]]
			{
				return commit();
			}

			auto& counters = ps5::rsxfast::stats();
			const u64 epoch = ps5::rsxfast::submits();

			// The first commit (no set or no template yet) writes as commit() does, and is remembered like any other.
			const bool first = !m_descriptor_set || m_descriptor_template.empty();
			counters.dc_lookups++;

			if (const VkDescriptorSet* found = first ? nullptr : m_ps5_sets.find(hash, epoch, [this](const std::vector<descriptor_slot_t>& kept)
				{
					return ps5_same_slots(kept, m_descriptor_slots);
				}))
			{
				counters.dc_hits++;
				m_ps5_last_commit = s_ps5_trim_clock.load();

				// descriptor_set::init: queued writes that cannot wait are flushed, as when commit() allocates a set; those of the set found
				// were queued when it was written, in this command buffer, and reach the driver before its submit as they would have.
				m_descriptor_set = *found;

				// The slots' dirty marks stay as they are: they tell update_descriptor_template which slots differ from what the template
				// stored last, and the next set written gets every slot from the template.
				m_any_descriptors_dirty = false;
				return *found;
			}

			if (const auto newest = m_ps5_sets.newest(); newest && !first)
			{
				ps5_count_miss(newest->key, m_descriptor_slots, kind);
			}

			const VkDescriptorSet written = commit();
			m_ps5_sets.store(hash, epoch, m_descriptor_slots, written);
			counters.dc_stored++;
			return written;
		}

		void descriptor_table_t::ps5_trim()
		{
			// The caller holds s_ps5_tables_lock and has taken the table out of the list.
			m_ps5_sets.release(); // ps5sx3-tod-desc: its sets go with the pool
			m_descriptor_set.ps5_release();

			if (auto pool = m_descriptor_pool.release())
			{
				auto release = std::make_unique<vk::gc_callback_t>([pool]()
				{
					pool->destroy();
					delete pool;
				});
				vk::get_gc()->dispose(release);
			}
		}

		// The tables idle for `idle` ticks or more give their pools back; returns how many did (and how many are left in `left`).
		static usz ps5_trim_tables_idle_for(u64 now, u64 idle, usz& left)
		{
			usz trimmed = 0;
			std::lock_guard lock(s_ps5_tables_lock);

			for (auto it = s_ps5_tables.begin(); it != s_ps5_tables.end();)
			{
				descriptor_table_t* table = *it;

				if (now - table->m_ps5_last_commit < idle)
				{
					++it;
					continue;
				}

				it = s_ps5_tables.erase(it);
				table->ps5_trim();
				trimmed++;
			}

			left = s_ps5_tables.size();
			return trimmed;
		}

		usz ps5_trim_descriptor_pools_now(u64 idle_flips)
		{
			// TB19.6: under memory pressure (VKGSRender::on_vram_exhausted): the pools of tables that have not committed for `idle_flips` flips go
			// to the garbage collector now (destroyed after the current event's GPU work, as in the pass below; a table that committed in this
			// frame has m_ps5_last_commit == the clock and stays).
			usz left = 0;
			const usz trimmed = ps5_trim_tables_idle_for(s_ps5_trim_clock.load(), std::max<u64>(idle_flips, 2), left);

			if (trimmed)
			{
				rsx_log.warning("[PS5SX3] Descriptor pools: %u idle pipeline pool(s) given back for memory, %u in use",
					static_cast<u32>(trimmed), static_cast<u32>(left));
			}

			return trimmed;
		}

		void ps5_trim_descriptor_pools()
		{
			const u64 now = ++s_ps5_trim_clock;

			if (now % s_ps5_trim_every)
			{
				return;
			}

			usz left = 0;
			const usz trimmed = ps5_trim_tables_idle_for(now, s_ps5_trim_idle, left);

			static u64 s_logged_at = 0;
			static usz s_trimmed_since = 0;
			s_trimmed_since += trimmed;

			// At most a line a minute (3600 flips at 60), and only when something went.
			if (s_trimmed_since && now - s_logged_at >= 3600)
			{
				rsx_log.notice("[PS5SX3] Descriptor pools: %u idle pipeline pool(s) given back since the last line, %u in use",
					static_cast<u32>(s_trimmed_since), static_cast<u32>(left));
				s_logged_at = now;
				s_trimmed_since = 0;
			}
		}
#endif
	}
}
