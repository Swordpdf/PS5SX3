#include "stdafx.h"
#include "sys_memory.h"

#include "Emu/Memory/vm_locking.h"
#include "Emu/CPU/CPUThread.h"
#include "Emu/Cell/ErrorCodes.h"
#include "Emu/Cell/SPUThread.h"
#include "Emu/Cell/PPUThread.h"
#include "Emu/IdManager.h"

#include "util/asm.hpp"

#ifdef RPCS3_PLATFORM_PS5
#include "Emu/System.h"
#include "ps5/platform/ps5_title_quirks.h"

#include <chrono>
#include <deque>
#include <thread>
#endif

LOG_CHANNEL(sys_memory);

//
static shared_mutex s_memstats_mtx;

// This struct is for reduced logging repetition
struct last_reported_memory_stats
{
	struct inner_body
	{
		u32 prev_total = umax;
		u32 prev_avail = umax;
	};

	atomic_t<inner_body> body{};
};

lv2_memory_container::lv2_memory_container(u32 size, bool from_idm) noexcept
	: size(size)
	, id{from_idm ? idm::last_id() : SYS_MEMORY_CONTAINER_ID_INVALID}
{
}

lv2_memory_container::lv2_memory_container(utils::serial& ar, bool from_idm) noexcept
	: size(ar)
	, id{from_idm ? idm::last_id() : SYS_MEMORY_CONTAINER_ID_INVALID}
	, used(ar.pop<s32>())
{
}

std::function<void(void*)> lv2_memory_container::load(utils::serial& ar)
{
	// Use idm::last_id() only for the instances at IDM
	return [ptr = make_shared<lv2_memory_container>(stx::exact_t<utils::serial&>(ar), true)](void* storage)
	{
		*static_cast<atomic_ptr<lv2_memory_container>*>(storage) = ptr;
	};
}

void lv2_memory_container::save(utils::serial& ar)
{
	ar(size, used);
}

lv2_memory_container* lv2_memory_container::search(u32 id)
{
	if (id != SYS_MEMORY_CONTAINER_ID_INVALID)
	{
		return idm::check_unlocked<lv2_memory_container>(id);
	}

	return &g_fxo->get<lv2_memory_container>();
}

struct sys_memory_address_table
{
	atomic_t<lv2_memory_container*> addrs[65536]{};
	std::array<u32, 2> secondary_areas{};
	std::mutex mutex;

	sys_memory_address_table() = default;

	SAVESTATE_INIT_POS(id_manager::id_map<lv2_memory_container>::savestate_init_pos + 0.1);

	sys_memory_address_table(utils::serial& ar)
	{
		// First: address, second: conatiner ID (SYS_MEMORY_CONTAINER_ID_INVALID for global FXO memory container)
		std::unordered_map<u16, u32> mm;
		ar(mm, secondary_areas);

		for (const auto& [addr, id] : mm)
		{
			addrs[addr] = ensure(lv2_memory_container::search(id));
		}
	}

	void save(utils::serial& ar)
	{
		USING_SERIALIZATION_VERSION(lv2_memory);

		std::unordered_map<u16, u32> mm;

		for (auto& ctr : addrs)
		{
			if (const auto ptr = +ctr)
			{
				mm[static_cast<u16>(&ctr - addrs)] = ptr->id;
			}
		}

		ar(mm, secondary_areas);
	}

	u32 allocate(u32 size, u32 align)
	{
		constexpr u32 _256mb = 0x10000000;
		const auto location = align == 0x10000 ? vm::user64k : vm::user1m;
		const u64 flags = (align == 0x10000 ? vm::block_size_64k : vm::block_size_1m) | vm::bf0_0x1;
		const u32 area_size = utils::align(size, _256mb);
		const auto area = vm::reserve_map(location, 0, area_size, flags);

		if (!area)
		{
			return 0;
		}

		if (u32 addr = area->alloc(size, nullptr, align))
		{
			return addr;
		}

		// Check if secondary area is mapped already
		if (u32 base_non0 = atomic_storage<u32>::load(secondary_areas[align == 0x10000 ? 0 : 1]))
		{
			if (u32 addr = ensure(vm::get(vm::any, base_non0))->alloc(size, nullptr, align))
			{
				return addr;
			}

			fmt::throw_exception("Uncharted area of allocations (size=0x%x, align=0x%x)", size, align);
		}

		if (size > _256mb)
		{
			fmt::throw_exception("Uncharted area of allocations (size=0x%x, align=0x%x)", size, align);
		}

		std::lock_guard lock(mutex);
		auto& base = secondary_areas[align == 0x10000 ? 0 : 1];
		const auto secondary = base ? vm::get(vm::any, base) : vm::find_map(area_size, _256mb, flags);

		if (!secondary)
		{
			return 0;
		}

		if (!base)
		{
			atomic_storage<u32>::store(base, secondary->addr);
		}

		if (u32 addr = secondary->alloc(size, nullptr, align))
		{
			return addr;
		}

		fmt::throw_exception("Uncharted area of allocations (size=0x%x, align=0x%x)", size, align);
		return 0;
	}
};

u32 allocate_user_memory(u32 size, u32 align)
{
	return g_fxo->get<sys_memory_address_table>().allocate(size, align);
}

#ifdef RPCS3_PLATFORM_PS5
// PS5SX3 TB19.7: for the games ps5_title_quirks.h lists (memory_free_grace: Alice: Madness Returns), a block of the default container that
// sys_memory_free gives back stays mapped for k_memory_free_grace_ms before it is unmapped and its size goes back to the container: the
// game's SPU jobs still write to blocks it has just freed (Kynapse's AsyncManager start), which on a PS3 they are done with by then. The
// address is the game's no more at once (a second free of it is CELL_EINVAL). The memory comes back when the time is up (at the next
// allocation or free), before an allocation that would otherwise fail, and the oldest first when more than k_memory_free_grace_max_bytes
// is held. A savestate made in that moment keeps the held blocks allocated.
struct ps5_memory_free_grace
{
	struct held_block
	{
		u32 addr;
		u32 size;
		std::chrono::steady_clock::time_point due;
	};

	std::mutex mutex;
	std::deque<held_block> held;
	u64 held_bytes = 0;
	atomic_t<s32> enabled = -1; // -1: the title not looked at yet
	atomic_t<u64> holds = 0;
	atomic_t<u32> compile_waited_ms = 0; // TB22: what the frees waited for SPU compiles in all (ps5_title_quirks.h memory_free_compile_wait)
	atomic_t<u32> compile_waits = 0;

	bool on()
	{
		s32 state = enabled;

		if (state < 0)
		{
			state = ps5::quirks::memory_free_grace(Emu.GetTitleID()) ? 1 : 0;
			enabled = state;
		}

		return state > 0;
	}

	// The held blocks to free now, oldest first: those whose time is up, or all of them.
	std::vector<held_block> take(bool all)
	{
		std::vector<held_block> out;
		std::lock_guard lock(mutex);
		const auto now = std::chrono::steady_clock::now();

		while (!held.empty() && (all || held.front().due <= now))
		{
			held_bytes -= held.front().size;
			out.push_back(held.front());
			held.pop_front();
		}

		return out;
	}

	// Holds a freed block; returns the oldest ones to free now when more than the most would be held.
	std::vector<held_block> hold(u32 addr, u32 size)
	{
		std::vector<held_block> out;
		std::lock_guard lock(mutex);
		held.push_back({addr, size, std::chrono::steady_clock::now() + std::chrono::milliseconds(ps5::quirks::k_memory_free_grace_ms)});
		held_bytes += size;

		while (held_bytes > ps5::quirks::k_memory_free_grace_max_bytes)
		{
			held_bytes -= held.front().size;
			out.push_back(held.front());
			held.pop_front();
		}

		return out;
	}

	u64 bytes()
	{
		std::lock_guard lock(mutex);
		return held_bytes;
	}
};

// Unmaps held blocks and gives their size back to the default container (only its blocks are held): whether there was any.
static bool ps5_free_held(std::vector<ps5_memory_free_grace::held_block>&& blocks)
{
	auto& dct = g_fxo->get<lv2_memory_container>();

	for (const auto& block : blocks)
	{
		const auto size = ensure(vm::dealloc(block.addr));
		reader_lock{id_manager::g_mutex}, dct.free(size);
	}

	return !blocks.empty();
}

// Frees the held blocks whose time is up, or all of them (before an allocation that would otherwise fail): whether any was freed.
static bool ps5_free_held_due(bool all)
{
	auto& grace = g_fxo->get<ps5_memory_free_grace>();
	return grace.on() && ps5_free_held(grace.take(all));
}
#endif

// Todo: fix order of error checks

error_code sys_memory_allocate(cpu_thread& cpu, u64 size, u64 flags, vm::ptr<u32> alloc_addr)
{
	cpu.state += cpu_flag::wait;

	sys_memory.warning("sys_memory_allocate(size=0x%x, flags=0x%llx, alloc_addr=*0x%x)", size, flags, alloc_addr);

	if (!size)
	{
		return {CELL_EALIGN, size};
	}

	// Check allocation size
	const u32 align =
		flags == SYS_MEMORY_PAGE_SIZE_1M ? 0x100000 :
		flags == SYS_MEMORY_PAGE_SIZE_64K ? 0x10000 :
		flags == 0 ? 0x100000 : 0;

	if (!align)
	{
		return {CELL_EINVAL, flags};
	}

	if (size % align)
	{
		return {CELL_EALIGN, size};
	}

	// Get "default" memory container
	auto& dct = g_fxo->get<lv2_memory_container>();

#ifdef RPCS3_PLATFORM_PS5
	// TB19.7: the blocks held after their free (ps5_memory_free_grace) whose time is up go first; all of them if this would fail without.
	ps5_free_held_due(false);
#endif

	// Try to get "physical memory"
	if (!dct.take(size))
	{
#ifdef RPCS3_PLATFORM_PS5
		if (!ps5_free_held_due(true) || !dct.take(size))
#endif
		{
			return {CELL_ENOMEM, dct.size - dct.used};
		}
	}

	u32 addr = allocate_user_memory(static_cast<u32>(size), align);

#ifdef RPCS3_PLATFORM_PS5
	if (!addr && ps5_free_held_due(true))
	{
		addr = allocate_user_memory(static_cast<u32>(size), align);
	}
#endif

	if (addr)
	{
		ensure(!g_fxo->get<sys_memory_address_table>().addrs[addr >> 16].exchange(&dct));

		if (alloc_addr)
		{
			sys_memory.notice("sys_memory_allocate(): Allocated 0x%x address (size=0x%x)", addr, size);

			vm::lock_sudo(addr, static_cast<u32>(size));
			cpu.check_state();
			*alloc_addr = addr;
			return CELL_OK;
		}

		sys_memory_free(cpu, addr);
		return CELL_EFAULT;
	}

	dct.free(size);
	return CELL_ENOMEM;
}

error_code sys_memory_allocate_from_container(cpu_thread& cpu, u64 size, u32 cid, u64 flags, vm::ptr<u32> alloc_addr)
{
	cpu.state += cpu_flag::wait;

	sys_memory.warning("sys_memory_allocate_from_container(size=0x%x, cid=0x%x, flags=0x%llx, alloc_addr=*0x%x)", size, cid, flags, alloc_addr);

	if (!size)
	{
		return {CELL_EALIGN, size};
	}

	// Check allocation size
	const u32 align =
		flags == SYS_MEMORY_PAGE_SIZE_1M ? 0x100000 :
		flags == SYS_MEMORY_PAGE_SIZE_64K ? 0x10000 :
		flags == 0 ? 0x100000 : 0;

	if (!align)
	{
		return {CELL_EINVAL, flags};
	}

	if (size % align)
	{
		return {CELL_EALIGN, size};
	}

	const auto ct = idm::get<lv2_memory_container>(cid, [&](lv2_memory_container& ct) -> CellError
	{
		// Try to get "physical memory"
		if (!ct.take(size))
		{
			return CELL_ENOMEM;
		}

		return {};
	});

	if (!ct)
	{
		return CELL_ESRCH;
	}

	if (ct.ret)
	{
		return {ct.ret, ct->size - ct->used};
	}

	u32 addr = allocate_user_memory(static_cast<u32>(size), align);

#ifdef RPCS3_PLATFORM_PS5
	// TB19.7: the blocks held after their free share the address range: all of them go when it has no room for this one.
	if (!addr && ps5_free_held_due(true))
	{
		addr = allocate_user_memory(static_cast<u32>(size), align);
	}
#endif

	if (addr)
	{
		ensure(!g_fxo->get<sys_memory_address_table>().addrs[addr >> 16].exchange(ct.ptr.get()));

		if (alloc_addr)
		{
			sys_memory.notice("sys_memory_allocate_from_container(): Allocated 0x%x address (size=0x%x)", addr, size);

			vm::lock_sudo(addr, static_cast<u32>(size));
			cpu.check_state();
			*alloc_addr = addr;
			return CELL_OK;
		}

		sys_memory_free(cpu, addr);
		return CELL_EFAULT;
	}

	ct->free(size);
	return CELL_ENOMEM;
}

error_code sys_memory_free(cpu_thread& cpu, u32 addr)
{
	cpu.state += cpu_flag::wait;

	sys_memory.warning("sys_memory_free(addr=0x%x)", addr);

	const auto ct = addr % 0x10000 ? nullptr : g_fxo->get<sys_memory_address_table>().addrs[addr >> 16].exchange(nullptr);

	if (!ct)
	{
		return {CELL_EINVAL, addr};
	}

#ifdef RPCS3_PLATFORM_PS5
	// TB19.7: for the games ps5_title_quirks.h lists (Alice: Madness Returns), a block of the default container stays mapped for a moment
	// (ps5_memory_free_grace): the game's SPU jobs still write to it.
	if (auto& grace = g_fxo->get<ps5_memory_free_grace>(); grace.on())
	{
		ps5_free_held(grace.take(false));

		if (ct == &g_fxo->get<lv2_memory_container>())
		{
			// TB19.8: the size from the block's own list (TB19.7 asked peek() for the allocation's shm: none in the game's preallocated
			// user memory, so the size was 0 and no block was ever held)
			const auto block = vm::get(vm::any, addr);
			const u64 block_size = block ? block->alloc_size(addr) : 0;

			// TB22: while SPU functions are being compiled the game's SPU jobs still run their slow fallback; the thread that frees their
			// memory waits until the code is in (ps5_title_quirks.h memory_free_compile_wait). Its state is cpu_flag::wait (above), so the
			// other threads do not wait for it.
			if (const u32 compiles = spu_thread::g_spu_work_count;
				ps5::quirks::memory_free_compile_wait(Emu.GetTitleID(), block_size, compiles, grace.compile_waited_ms))
			{
				const auto t0 = std::chrono::steady_clock::now();
				const auto waited = [&] { return static_cast<u32>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count()); };

				while (spu_thread::g_spu_work_count && !cpu.is_stopped() && waited() < ps5::quirks::k_memory_free_compile_wait_ms)
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}

				const bool done = !spu_thread::g_spu_work_count;

				if (!cpu.is_stopped())
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(ps5::quirks::k_memory_free_compile_margin_ms));
				}

				const u32 ms = waited();
				grace.compile_waited_ms += ms;

				if (grace.compile_waits++ < 8)
				{
					sys_memory.notice("PS5: %s freed 0x%x (0x%llx bytes) while %u SPU recompiler worker(s) compiled: waited %u ms (%s; %u ms in all, "
						"ps5_title_quirks.h memory_free_compile_wait)", Emu.GetTitleID(), addr, block_size, compiles, ms,
						done ? "the compiles were done" : "they were still running", +grace.compile_waited_ms);
				}
			}

			if (ps5::quirks::memory_free_grace_holds(Emu.GetTitleID(), block_size))
			{
				if (grace.holds++ == 0)
				{
					sys_memory.notice("PS5: freed blocks of %s (up to 0x%llx bytes) stay mapped %u ms before they are unmapped (ps5_title_quirks.h): "
						"its SPU jobs still write to blocks it has just freed", Emu.GetTitleID(), ps5::quirks::k_memory_free_grace_max_block,
						ps5::quirks::k_memory_free_grace_ms);
				}

				ps5_free_held(grace.hold(addr, static_cast<u32>(block_size)));
				return CELL_OK;
			}
		}
	}
#endif

	const auto size = (ensure(vm::dealloc(addr)));
	reader_lock{id_manager::g_mutex}, ct->free(size);
	return CELL_OK;
}

error_code sys_memory_get_page_attribute(ppu_thread& ppu, u32 addr, vm::ptr<sys_page_attr_t> attr)
{
	ppu.state += cpu_flag::wait;

	sys_memory.trace("sys_memory_get_page_attribute(addr=0x%x, attr=*0x%x)", addr, attr);

	if ((addr >> 28) == (ppu.stack_addr >> 28))
	{
		// Stack address: fast path
		if (!(addr >= ppu.stack_addr && addr < ppu.stack_addr + ppu.stack_size) && !vm::check_addr(addr))
		{
			return { CELL_EINVAL, addr };
		}

		if (!vm::check_addr(attr.addr(), vm::page_readable, attr.size()))
		{
			return CELL_EFAULT;
		}

		attr->attribute = 0x40000ull; // SYS_MEMORY_PROT_READ_WRITE
		attr->access_right = SYS_MEMORY_ACCESS_RIGHT_PPU_THR;
		attr->page_size = 4096;
		attr->pad = 0; // Always write 0
		return CELL_OK;
	}

	const auto [ok, vm_flags] = vm::get_addr_flags(addr);

	if (!ok || addr >= SPU_FAKE_BASE_ADDR)
	{
		return { CELL_EINVAL, addr };
	}

	if (!vm::check_addr(attr.addr(), vm::page_readable, attr.size()))
	{
		return CELL_EFAULT;
	}

	attr->attribute = 0x40000ull; // SYS_MEMORY_PROT_READ_WRITE (TODO)
	attr->access_right = SYS_MEMORY_ACCESS_RIGHT_ANY; // TODO: Report accurately

	if (vm_flags & vm::page_1m_size)
	{
		attr->page_size = 0x100000;
	}
	else if (vm_flags & vm::page_64k_size)
	{
		attr->page_size = 0x10000;
	}
	else
	{
		//attr->page_size = 4096;
		fmt::throw_exception("Unreachable");
	}

	attr->pad = 0; // Always write 0
	return CELL_OK;
}

error_code sys_memory_get_user_memory_size(cpu_thread& cpu, vm::ptr<sys_memory_info_t> mem_info)
{
	cpu.state += cpu_flag::wait;

	// Get "default" memory container
	auto& dct = g_fxo->get<lv2_memory_container>();

	sys_memory_info_t out{};
	{
		::reader_lock lock(s_memstats_mtx);

		out.total_user_memory = dct.size;
		out.available_user_memory = dct.size - dct.used;

#ifdef RPCS3_PLATFORM_PS5
		// TB19.7: blocks held after their free (ps5_memory_free_grace) are free memory for the game.
		out.available_user_memory += static_cast<u32>(g_fxo->get<ps5_memory_free_grace>().bytes());
#endif

		// Scan other memory containers
		idm::select<lv2_memory_container>([&](u32, lv2_memory_container& ct)
		{
			out.total_user_memory -= ct.size;
		});
	}

	typename last_reported_memory_stats::inner_body now;
	now.prev_total = out.total_user_memory;
	now.prev_avail = out.available_user_memory;

	now = g_fxo->get<last_reported_memory_stats>().body.exchange(now);

	if (now.prev_total != out.total_user_memory || now.prev_avail != out.available_user_memory)
	{
		// Log on change
		sys_memory.warning("sys_memory_get_user_memory_size(mem_info=*0x%x): Avail=0x%x, Total=0x%x", mem_info, out.available_user_memory, out.total_user_memory);
	}
	else
	{
		sys_memory.trace("sys_memory_get_user_memory_size(mem_info=*0x%x): Avail=0x%x, Total=0x%x", mem_info, out.available_user_memory, out.total_user_memory);
	}

	cpu.check_state();
	*mem_info = out;
	return CELL_OK;
}

error_code sys_memory_get_user_memory_stat(cpu_thread& cpu, vm::ptr<sys_memory_user_memory_stat_t> mem_stat)
{
	cpu.state += cpu_flag::wait;

	sys_memory.todo("sys_memory_get_user_memory_stat(mem_stat=*0x%x)", mem_stat);

	return CELL_OK;
}

error_code sys_memory_container_create(cpu_thread& cpu, vm::ptr<u32> cid, u64 size)
{
	cpu.state += cpu_flag::wait;

	sys_memory.warning("sys_memory_container_create(cid=*0x%x, size=0x%x)", cid, size);

	// Round down to 1 MB granularity
	size &= ~0xfffff;

	if (!size)
	{
		return CELL_ENOMEM;
	}

	auto& dct = g_fxo->get<lv2_memory_container>();

	std::lock_guard lock(s_memstats_mtx);

	// Try to obtain "physical memory" from the default container
	if (!dct.take(size))
	{
		return CELL_ENOMEM;
	}

	// Create the memory container
	if (const u32 id = idm::make<lv2_memory_container>(static_cast<u32>(size), true))
	{
		cpu.check_state();
		*cid = id;
		return CELL_OK;
	}

	dct.free(size);
	return CELL_EAGAIN;
}

error_code sys_memory_container_destroy(cpu_thread& cpu, u32 cid)
{
	cpu.state += cpu_flag::wait;

	sys_memory.warning("sys_memory_container_destroy(cid=0x%x)", cid);

	std::lock_guard lock(s_memstats_mtx);

	const auto ct = idm::withdraw<lv2_memory_container>(cid, [](lv2_memory_container& ct) -> CellError
	{
		// Check if some memory is not deallocated (the container cannot be destroyed in this case)
		if (!ct.used.compare_and_swap_test(0, ct.size))
		{
			return CELL_EBUSY;
		}

		return {};
	});

	if (!ct)
	{
		return CELL_ESRCH;
	}

	if (ct.ret)
	{
		return ct.ret;
	}

	// Return "physical memory" to the default container
	g_fxo->get<lv2_memory_container>().free(ct->size);

	return CELL_OK;
}

error_code sys_memory_container_get_size(cpu_thread& cpu, vm::ptr<sys_memory_info_t> mem_info, u32 cid)
{
	cpu.state += cpu_flag::wait;

	sys_memory.warning("sys_memory_container_get_size(mem_info=*0x%x, cid=0x%x)", mem_info, cid);

	const auto ct = idm::get_unlocked<lv2_memory_container>(cid);

	if (!ct)
	{
		return CELL_ESRCH;
	}

	cpu.check_state();
	mem_info->total_user_memory = ct->size; // Total container memory
	mem_info->available_user_memory = ct->size - ct->used; // Available container memory

	return CELL_OK;
}

error_code sys_memory_container_destroy_parent_with_childs(cpu_thread& cpu, u32 cid, u32 must_0, vm::ptr<u32> mc_child)
{
	sys_memory.warning("sys_memory_container_destroy_parent_with_childs(cid=0x%x, must_0=%d, mc_child=*0x%x)", cid, must_0, mc_child);

	if (must_0)
	{
		return CELL_EINVAL;
	}

	// Multi-process is not supported yet so child containers mean nothing at the moment
	// Simply destroy parent
	return sys_memory_container_destroy(cpu, cid);
}
