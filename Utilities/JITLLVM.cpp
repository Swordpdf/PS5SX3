#include "util/types.hpp"
#include "util/sysinfo.hpp"
#include "Utilities/Thread.h"
#include "JIT.h"
#include "StrFmt.h"
#include "File.h"
#include "util/logs.hpp"
#include "mutex.h"
#include "util/vm.hpp"
#include "util/asm.hpp"
#include "Crypto/unzip.h"

#include <charconv>

#if defined(__APPLE__)
#include <pthread.h>
#elif defined(ANDROID)
#include "util/cctype.hpp"
#endif

LOG_CHANNEL(jit_log, "JIT");

#ifdef LLVM_AVAILABLE

#include <unordered_map>

#ifdef _MSC_VER
#pragma warning(push, 0)
#else
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wold-style-cast"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wstrict-aliasing"
#pragma GCC diagnostic ignored "-Wredundant-decls"
#pragma GCC diagnostic ignored "-Weffc++"
#pragma GCC diagnostic ignored "-Wmissing-noreturn"
#endif
#include <llvm/Support/CodeGen.h>
#include "llvm/Support/TargetSelect.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/ExecutionEngine/ExecutionEngine.h"
#include "llvm/ExecutionEngine/RTDyldMemoryManager.h"
#include "llvm/ExecutionEngine/ObjectCache.h"
#include "llvm/ExecutionEngine/JITEventListener.h"
#include "llvm/Object/ObjectFile.h"
#include "llvm/Object/SymbolSize.h"
#ifdef _MSC_VER
#pragma warning(pop)
#else
#pragma GCC diagnostic pop
#endif

#ifdef ARCH_ARM64
#include "Emu/CPU/Backends/AArch64/AArch64Common.h"
#endif

#ifdef RPCS3_PLATFORM_PS5
#include "ps5/memory/vm_ps5.h"
#include "ps5/platform/ps5_llvm_symbols.h"
// PS5SX3 TB9: the checks of the object cache (a damaged cached object is compiled again, never handed to LLVM).
#include "ps5/platform/ps5_jit_cache.h"
#include "ps5/filesystem/ps5_cache_full.h"
#endif

namespace
{
	thread_local std::string* g_llvm_fatal_message = nullptr;

	template <typename F>
	bool run_recoverable_llvm(F&& func, std::string& error)
	{
		error.clear();

		// Run LLVM codegen in a disposable thread. If LLVM invokes the fatal
		// handler, only this helper thread exits.
		named_thread worker("LLVM JIT", [&]()
		{
#if defined(__APPLE__)
			pthread_jit_write_protect_np(false);
#endif
			g_llvm_fatal_message = &error;

			std::forward<F>(func)();

			g_llvm_fatal_message = nullptr;
#if defined(__APPLE__)
			pthread_jit_write_protect_np(true);
#endif
		});

		worker();
		const bool result = static_cast<thread_state>(worker) == thread_state::finished;

		if (!result && error.empty())
		{
			error = "LLVM crash recovery invoked";
		}

		return result;
	}
}

const bool jit_initialize = []() -> bool
{
	llvm::InitializeNativeTarget();
	llvm::InitializeNativeTargetAsmPrinter();
	llvm::InitializeNativeTargetAsmParser();
	LLVMLinkInMCJIT();
#ifdef RPCS3_PLATFORM_PS5
	// No dlsym() on the PS5: the C library and compiler runtime functions LLVM's code may call are registered by
	// the title (ps5/platform/ps5_llvm_symbols.cpp).
	ps5::jit::register_llvm_symbols();
#endif
	return true;
}();

[[noreturn]] static void null(const char* name)
{
	fmt::throw_exception("Null function: %s", name);
}

namespace vm
{
	extern u8* const g_sudo_addr;
}

static shared_mutex null_mtx;

#ifdef RPCS3_PLATFORM_PS5
// RPCS3-PS5: the line for a name LLVM's code asks for that nothing gives it. TB15.3: "__mfspr_<n>" / "__mtspr_<n>" are what
// PPUTranslator emits for a special-purpose register it does not emulate (the default of MFSPR / MTSPR: not XER, LR, CTR, VRSAVE or the
// time base). No build of RPCS3 has such a function (upstream's link table neither: on a desktop the name also ends in the null function,
// and the interpreter stops on the same instruction with "MTSPR 0x<n>"), so it is not something ps5_llvm_symbols.cpp lacks: the line says
// what it is. A TB15.2 tester's God of War: Ascension compiled '__mtspr_64' four times and never reached it in 80+ minutes.
static void log_missing_symbol(const std::string& name, const char* where)
{
	if (name.starts_with("__mtspr_") || name.starts_with("__mfspr_"))
	{
		jit_log.warning("LLVM: '%s': the game's code has an %s of SPR %s, which RPCS3 does not emulate (no build has this function, upstream's "
			"neither): the emulation stops with \"Null function\" only if that instruction runs%s", name, name[3] == 't' ? "mtspr" : "mfspr",
			name.substr(8), where);
		return;
	}

	jit_log.error("LLVM: '%s' is not among the functions the PS5 build gives LLVM's code (ps5_llvm_symbols.cpp): calling it ends the program%s",
		name, where);
}
#endif

static std::unordered_map<std::string, u64> null_funcs;

static u64 make_null_function(const std::string& name)
{
	if (name.starts_with("__0x"))
	{
		u32 addr = -1;
		auto res = std::from_chars(name.c_str() + 4, name.c_str() + name.size(), addr, 16);

		if (res.ec == std::errc() && res.ptr == name.c_str() + name.size() && addr < 0x8000'0000)
		{
			fmt::throw_exception("Unhandled symbols cementing! (name='%s'", name);
		}
	}

	std::lock_guard lock(null_mtx);

	if (u64& func_ptr = null_funcs[name]) [[likely]]
	{
		// Already exists
		return func_ptr;
	}
	else
	{
		using namespace asmjit;

		// Build a "null" function that contains its name
		const auto func = build_function_asm<void (*)()>("NULL", [&](native_asm& c, auto& args)
		{
#if defined(ARCH_X64)
			Label data = c.newLabel();
			c.lea(args[0], x86::qword_ptr(data, 0));
			c.jmp(Imm(&null));
			c.align(AlignMode::kCode, 16);
			c.bind(data);

			// Copy function name bytes
			for (char ch : name)
				c.db(ch);
			c.db(0);
			c.align(AlignMode::kData, 16);
#else
			// AArch64 implementation
			Label data = c.newLabel();
			Label jump_address = c.newLabel();
			c.ldr(args[0], arm::ptr(data, 0));
			c.ldr(a64::x14, arm::ptr(jump_address, 0));
			c.br(a64::x14);

			// Data frame
			c.align(AlignMode::kCode, 16);
			c.bind(jump_address);
			c.embedUInt64(reinterpret_cast<u64>(&null));

			c.align(AlignMode::kData, 16);
			c.bind(data);
			c.embed(name.c_str(), name.size());
			c.embedUInt8(0U);
			c.align(AlignMode::kData, 16);
#endif
		});

		func_ptr = reinterpret_cast<u64>(func);
		return func_ptr;
	}
}

struct JITAnnouncer : llvm::JITEventListener
{
	void notifyObjectLoaded(u64, const llvm::object::ObjectFile& obj, const llvm::RuntimeDyld::LoadedObjectInfo& info) override
	{
		using namespace llvm;

		object::OwningBinary<object::ObjectFile> debug_obj_ = info.getObjectForDebug(obj);
		if (!debug_obj_.getBinary())
		{
#ifdef __linux__
			jit_log.error("LLVM: Failed to announce JIT events (no debug object)");
#endif
			return;
		}

		const object::ObjectFile& debug_obj = *debug_obj_.getBinary();

		for (const auto& [sym, size] : computeSymbolSizes(debug_obj))
		{
			Expected<object::SymbolRef::Type> type_ = sym.getType();
			if (!type_ || *type_ != object::SymbolRef::ST_Function)
				continue;

			Expected<StringRef> name = sym.getName();
			if (!name)
				continue;

			Expected<u64> addr = sym.getAddress();
			if (!addr)
				continue;

			jit_announce(*addr, size, {name->data(), name->size()});
		}
	}
};

// Simple memory manager
struct MemoryManager1 : llvm::RTDyldMemoryManager
{
	// 256 MiB for code or data
	static constexpr u64 c_max_size = 0x1000'0000;

	// Allocation unit (2M)
	static constexpr u64 c_page_size = 2 * 1024 * 1024;

	// Reserve 256 MiB blocks
	void* m_code_mems = nullptr;
	void* m_data_ro_mems = nullptr;
	void* m_data_rw_mems = nullptr;

	u64 code_ptr = 0;
	u64 data_ro_ptr = 0;
	u64 data_rw_ptr = 0;

#ifdef RPCS3_PLATFORM_PS5
	// RPCS3-PS5: the memory for code stays read-write in a compiler whose code never runs (jit_compiler's flag 0x4). (AI-assisted)
	utils::protection m_code_prot = utils::protection::wx;
#endif

	static void commit_memory(u8* ptr, u64 size, utils::protection prot)
	{
#ifdef RPCS3_PLATFORM_PS5
		// PS5's executable mappings are committed by sceKernelMprotect.  Large
		// WX ranges (the normal LLVM allocation unit is 512 KiB/2 MiB) fail on
		// retail firmware even though the enclosing address range is reserved.
		// Commit code in the console's 64 KiB granularity instead.  Data keeps
		// the regular bulk path so this has no cost outside JIT code creation.
		// (2 MiB while ps5.yml's "Large Commits" covers code, which asks for 2 MiB pages: ps5::mem::code_commit_unit().)
		if (prot == utils::protection::wx)
		{
			const u64 ps5_jit_page_size = ps5::mem::code_commit_unit();

			for (u64 offset = 0; offset < size; offset += ps5_jit_page_size)
			{
				utils::memory_commit(ptr + offset, std::min(ps5_jit_page_size, size - offset), prot);
			}

			return;
		}
#endif
		utils::memory_commit(ptr, size, prot);
	}

	// First fallback for non-existing symbols
	// May be a memory container internally
	std::function<u64(const std::string&)> m_symbols_cement;

	MemoryManager1(std::function<u64(const std::string&)> symbols_cement = {}) noexcept
		: m_symbols_cement(std::move(symbols_cement))
	{
		auto ptr = reinterpret_cast<u8*>(utils::memory_reserve(c_max_size * 3, true));
#ifdef RPCS3_PLATFORM_PS5
		if (!ptr)
		{
			// The console's address space for reservations is finite (ps5/memory/vm_ps5.cpp logged how full it is): say what ends
			// this compile, instead of the commit at address 0 that follows.
			jit_log.error("LLVM: no address space is left for a block of JIT code (0x%x bytes)", c_max_size * 3);
		}
#endif
		m_code_mems = ptr;
		// ptr += c_max_size;
		// m_data_ro_mems = ptr;
		 ptr += c_max_size;
		m_data_rw_mems = ptr;
	}

	MemoryManager1(const MemoryManager1&) = delete;

	MemoryManager1& operator=(const MemoryManager1&) = delete;

	~MemoryManager1() override
	{
#ifdef RPCS3_PLATFORM_PS5
		// The address space is given back. The other platforms keep it (the #else branch), which costs them nothing in 47 bits; the
		// console's reservations share 152 GiB (ps5/memory/vm_ps5.h), and every module part of a PPU compile makes a compiler of its own
		// (ppu_initialize's "jit2"): 768 MiB each, several hundred for one game, which filled the arenas at file 72 of 75 of GTA IV's first
		// compile. What the dump of jit_announce keeps apart by address (a debugging aid, off here) does not matter on the console.
		// The release also returns what was committed: the pages are unmapped with the range.
		if (m_code_mems)
		{
			utils::memory_release(m_code_mems, c_max_size * 3);
		}
#else
		// Hack: don't release to prevent reuse of address space, see jit_announce
		// constexpr auto how_much = [](u64 pos) { return utils::align(pos, pos < c_page_size ? c_page_size / 4 : c_page_size); };
		// utils::memory_decommit(m_code_mems, how_much(code_ptr));
		// utils::memory_decommit(m_data_ro_mems, how_much(data_ro_ptr));
		// utils::memory_decommit(m_data_rw_mems, how_much(data_rw_ptr));
		utils::memory_decommit(m_code_mems, c_max_size * 3, true);
#endif
	}

	llvm::JITSymbol findSymbol(const std::string& name) override
	{
		u64 addr = RTDyldMemoryManager::getSymbolAddress(name);

		if (!addr && m_symbols_cement)
		{
			addr = m_symbols_cement(name);
		}

		if (!addr)
		{
#ifdef RPCS3_PLATFORM_PS5
			log_missing_symbol(name, "");
#endif
			addr = make_null_function(name);

			if (!addr)
			{
				fmt::throw_exception("Failed to link '%s'", name);
			}
		}

		return {addr, llvm::JITSymbolFlags::Exported};
	}

	u8* allocate(u64& alloc_pos, void* block, uptr size, u64 align, utils::protection prot)
	{
		align = align ? align : 16;
 
		const u64 sizea = utils::align(size, align);

		if (!size || align > c_page_size || sizea > c_max_size || sizea < size)
		{
			jit_log.fatal("Unsupported size/alignment (size=0x%x, align=0x%x)", size, align);
			return nullptr;
		}

		u64 oldp = alloc_pos;

		u64 olda = utils::align(oldp, align);

		ensure(olda >= oldp);
		ensure(olda < ~sizea);

		u64 newp = olda + sizea;

		if ((newp - 1) / c_max_size != (oldp - 1) / c_max_size)
		{
			constexpr usz num_of_allocations = 1;

			if ((newp - 1) / c_max_size > num_of_allocations)
			{
				// Allocating more than one region does not work for relocations, needs more robust solution
				fmt::throw_exception("Out of memory (size=0x%x, align=0x%x)", size, align);
			}
		}

		// Update allocation counter
		alloc_pos = newp;

		constexpr usz page_quarter = c_page_size / 4;

		// Optimization: split the first allocation to 512 KiB for single-module compilers
		if (oldp < c_page_size && align < page_quarter && (std::min(newp, c_page_size) - 1) / page_quarter != (oldp - 1) / page_quarter)
		{
			const u64 pagea = utils::align(oldp, page_quarter);
			const u64 psize = utils::align(std::min(newp, c_page_size) - pagea, page_quarter);
			commit_memory(reinterpret_cast<u8*>(block) + (pagea % c_max_size), psize, prot);

			// Advance
			oldp = pagea + psize;
		}

		if ((newp - 1) / c_page_size != (oldp - 1) / c_page_size)
		{
			// Allocate pages on demand
			const u64 pagea = utils::align(oldp, c_page_size);
			const u64 psize = utils::align(newp - pagea, c_page_size);
			commit_memory(reinterpret_cast<u8*>(block) + (pagea % c_max_size), psize, prot);
		}

		return reinterpret_cast<u8*>(block) + (olda % c_max_size);
	}

	u8* allocateCodeSection(uptr size, uint align, uint /*sec_id*/, llvm::StringRef /*sec_name*/) override
	{
#ifdef RPCS3_PLATFORM_PS5
		return allocate(code_ptr, m_code_mems, size, align, m_code_prot);
#else
		return allocate(code_ptr, m_code_mems, size, align, utils::protection::wx);
#endif
	}

	u8* allocateDataSection(uptr size, uint align, uint /*sec_id*/, llvm::StringRef /*sec_name*/, bool is_ro) override
	{
		if (is_ro)
		{
			// Disabled
			//return allocate(data_ro_ptr, m_data_ro_mems, size, align, utils::protection::rw);
		}

		return allocate(data_rw_ptr, m_data_rw_mems, size, align, utils::protection::rw);
	}

	bool finalizeMemory(std::string* = nullptr) override
	{
		return false;
	}

	void registerEHFrames(u8*, u64, usz) override
	{
	}

	void deregisterEHFrames() override
	{
	}
};

// Simple memory manager
struct MemoryManager2 : llvm::RTDyldMemoryManager
{
	// First fallback for non-existing symbols
	// May be a memory container internally
	std::function<u64(const std::string&)> m_symbols_cement;

	MemoryManager2(std::function<u64(const std::string&)> symbols_cement = {}) noexcept
		: m_symbols_cement(std::move(symbols_cement))
	{
	}

	~MemoryManager2() override
	{
	}

	llvm::JITSymbol findSymbol(const std::string& name) override
	{
		u64 addr = RTDyldMemoryManager::getSymbolAddress(name);

		if (!addr && m_symbols_cement)
		{
			addr = m_symbols_cement(name);
		}

		if (!addr)
		{
#ifdef RPCS3_PLATFORM_PS5
			log_missing_symbol(name, " (MM2)");
#endif
			addr = make_null_function(name);

			if (!addr)
			{
				fmt::throw_exception("Failed to link '%s' (MM2)", name);
			}
		}

		return {addr, llvm::JITSymbolFlags::Exported};
	}

	u8* allocateCodeSection(uptr size, uint align, uint /*sec_id*/, llvm::StringRef /*sec_name*/) override
	{
		return jit_runtime::alloc(size, align, true);
	}

	u8* allocateDataSection(uptr size, uint align, uint /*sec_id*/, llvm::StringRef /*sec_name*/, bool /*is_ro*/) override
	{
		return jit_runtime::alloc(size, align, false);
	}

	bool finalizeMemory(std::string* = nullptr) override
	{
		return false;
	}

	void registerEHFrames(u8*, u64, usz) override
	{
	}

	void deregisterEHFrames() override
	{
	}
};

// Helper class
class ObjectCache final : public llvm::ObjectCache
{
	const std::string& m_path;
	const std::add_pointer_t<jit_compiler> m_compiler = nullptr;

public:
	ObjectCache(const std::string& path, jit_compiler* compiler = nullptr)
		: m_path(path)
		, m_compiler(compiler)
	{
	}

	~ObjectCache() override = default;

	void notifyObjectCompiled(const llvm::Module* _module, llvm::MemoryBufferRef obj) override
	{
		std::string name = m_path;

		name.append(_module->getName());
		//fs::file(name, fs::rewrite).write(obj.getBufferStart(), obj.getBufferSize());
		name.append(".gz");

		if (!obj.getBufferSize())
		{
			jit_log.error("LLVM: Nothing to write: %s", name);
			return;
		}

		ensure(m_compiler);

#ifdef RPCS3_PLATFORM_PS5
		// RPCS3-PS5 (PS5SX3 TB11): on a full storage the object's writes return short instead of ending the emulator (Utilities/File.h,
		// fs::cache_writes); the object is then not kept (its temporary file goes with module_file) and is compiled again at the next start.
		fs::cache_writes cache_scope;
		const auto storage_full = [&]()
		{
			if (!cache_scope.full())
			{
				return false;
			}

			jit_log.warning("LLVM: the storage is full: the module file %s is not kept, and its module is compiled again at the next start", name);
			ps5::cachefull::tell("PPU cache", name);
			return true;
		};

		// PS5SX3: an object that gets no file is kept in memory until ppu_initialize has loaded it (ps5/platform/ps5_jit_cache.h, keep_object()):
		// with one object missing the whole PS3 module ran in the interpreter, a black screen for the player. (AI-assisted)
		const auto keep_in_memory = [&]()
		{
			fs::file memory = fs::make_stream<std::vector<u8>>();
			const bool made = zip(obj.getBufferStart(), obj.getBufferSize(), memory);
			memory.seek(0);

			if (made && ps5::jit_cache::keep_object(m_path + std::string(_module->getName()), memory.to_vector<u8>()))
			{
				jit_log.warning("LLVM: the object of %s is kept in memory for this run (%u KiB so far)", std::string(_module->getName()), ps5::jit_cache::kept_bytes() >> 10);
			}
			else
			{
				jit_log.error("LLVM: the object of %s could not be kept in memory either: its PS3 module runs in the interpreter", std::string(_module->getName()));
			}
		};
#endif

		fs::pending_file module_file;

		if (!module_file.open((name)))
		{
			jit_log.error("LLVM: Failed to create module file: %s (%s)", name, fs::g_tls_error);
#ifdef RPCS3_PLATFORM_PS5
			if (fs::g_tls_error == fs::error::nospace)
			{
				ps5::cachefull::tell("PPU cache", name);
			}

			keep_in_memory();
#endif
			return;
		}

		// Bold assumption about upper limit of space consumption
		const usz max_size = obj.getBufferSize() * 4;

		if (!m_compiler->add_sub_disk_space(0 - max_size))
		{
			jit_log.error("LLVM: Failed to create module file: %s (not enough disk space left)", name);
#ifdef RPCS3_PLATFORM_PS5
			keep_in_memory();
#endif
			return;
		}

		if (!zip(obj.getBufferStart(), obj.getBufferSize(), module_file.file))
		{
#ifdef RPCS3_PLATFORM_PS5
			keep_in_memory();

			if (storage_full())
			{
				ensure(m_compiler->add_sub_disk_space(max_size)); // (nothing of it is kept)
				return;
			}
#endif
			jit_log.error("LLVM: Failed to compress module: %s", std::string(_module->getName()));
			return;
		}

		jit_log.trace("LLVM: Created module: %s", std::string(_module->getName()));

		// Restore space that was overestimated
		ensure(m_compiler->add_sub_disk_space(max_size - module_file.file.size()));
#ifdef RPCS3_PLATFORM_PS5
		// RPCS3-PS5 (PS5SX3 TB9): fs::pending_file writes the object beside its real name ("＄<name>.<number>.tmp"), syncs it and renames it, so
		// a title closed or killed in the middle of the write leaves only the temporary file (ppu_initialize removes those at the next start).
		// Before the rename, the temporary file must also read back as the whole object LLVM made: zip() does not check the result of its last
		// writes, and a cached object that is not whole costs a recompile at the next start (load() below), or at worst a title that ends.
		if (const std::string why = verify_written(module_file.file, obj); !why.empty())
		{
			keep_in_memory();

			if (storage_full())
			{
				return; // the temporary file goes with module_file
			}

			jit_log.error("LLVM: the module file %s was not written whole (%s): it is not kept, and its module is compiled again at the next start", name, why);
			return; // the temporary file goes with module_file
		}

		if (!module_file.commit())
		{
			jit_log.error("LLVM: the module file %s could not be given its name (%s)", name, fs::g_tls_error);
			keep_in_memory();
			storage_full();
		}
		else if (!fs::is_file(name))
		{
			// PS5SX3: 4 reports of 1.0 (a PS5SX3 Helper of another folder had made the rename there): the object was gone and the game froze or
			// ended. (fs::rename() looks for that itself now; this line names any other case.) (AI-assisted)
			jit_log.error("LLVM: the module file %s was given its name but is not there (%s)", name, fs::g_tls_error);
			keep_in_memory();
		}
#else
		module_file.commit();
#endif
	}

#ifdef RPCS3_PLATFORM_PS5
	// Why the file `written` does not hold `obj` whole, gzip-compressed ("" when it does).
	static std::string verify_written(const fs::file& written, llvm::MemoryBufferRef obj)
	{
		const u64 size = written.size();
		std::vector<u8> bytes(size);
		std::vector<u8> back;
		std::string why;

		if (written.read_at(0, bytes.data(), size) != size)
		{
			return "it cannot be read back";
		}

		if (!ps5::jit_cache::gunzip_whole(bytes.data(), bytes.size(), back, why))
		{
			return why;
		}

		if (back.size() != obj.getBufferSize() || std::memcmp(back.data(), obj.getBufferStart(), back.size()) != 0)
		{
			return "it reads back as other bytes than the object LLVM made";
		}

		return {};
	}

	// The CPU of the objects (ELF's e_machine): the console's.
	static constexpr u16 c_object_machine = ps5::jit_cache::elf_machine_x86_64;

	// RPCS3-PS5 (PS5SX3 TB9): a cached object reaches LLVM only whole (ps5/platform/ps5_jit_cache.h has the story: a cached file that did not
	// begin with gzip's signature came out of unzip() as a buffer of zeros, LLVM read that as an empty COFF object, check() took it for a good
	// one, and RuntimeDyld ended the title with "Incompatible object format!" at every start). A file that is not whole is logged and deleted,
	// and nullptr makes the caller compile its module again: load_object() puts it in ppu_initialize's workload, getObject() lets MCJIT compile it.
	// `file_read` gets the name of the file the object came from.
	static std::unique_ptr<llvm::MemoryBuffer> load(const std::string& path, std::string* file_read = nullptr)
	{
		ps5::jit_cache::cached_object cached = ps5::jit_cache::read_cached_object(path, c_object_machine);

		if (!cached.problem.empty())
		{
			jit_log.error("LLVM: the cached object %s is damaged (%s): %s, so that its module is compiled again", cached.file, cached.problem,
				cached.removed ? std::string("it is deleted") : "it could not be deleted (" + cached.remove_error + ")");
			return nullptr;
		}

		if (cached.file.empty())
		{
			return nullptr; // never compiled
		}

		if (file_read)
		{
			*file_read = cached.file;
		}

		auto buf = llvm::WritableMemoryBuffer::getNewUninitMemBuffer(cached.bytes.size());
		std::memcpy(buf->getBufferStart(), cached.bytes.data(), cached.bytes.size());
		return buf;
	}

	// RPCS3-PS5 (PS5SX3 TB9): what RuntimeDyld::loadObject() ends the program over with report_fatal_error("Incompatible object format!"):
	// the first object a RuntimeDyld loads fixes the format (ELF: MCJIT's objects here) and every later one must have it. load() refuses such
	// files already; this asks LLVM's own reading of the object, so that no difference between the two can reach report_fatal_error(). ""
	// when the object can be loaded.
	static std::string incompatibility(const llvm::object::ObjectFile& obj)
	{
		if (!obj.isELF())
		{
			return "LLVM does not read it as an ELF object";
		}

		if (obj.getArch() != llvm::Triple(jit_compiler::triple1()).getArch())
		{
			return "LLVM reads it as an object for another CPU";
		}

		return {};
	}

	// A cached object that LLVM refuses although load() took it: deleted, like a damaged one.
	static void refuse(const std::string& file, const std::string& why)
	{
		std::string error;
		const bool removed = ps5::jit_cache::remove_file(file, error);
		jit_log.error("LLVM: the cached object %s cannot be loaded (%s): %s, so that its module is compiled again", file, why,
			removed ? std::string("it is deleted") : "it could not be deleted (" + error + ")");
	}

	// An object that load() took, read by LLVM: nullptr (and the file deleted) when LLVM cannot read it or RuntimeDyld would refuse it.
	static std::unique_ptr<llvm::object::ObjectFile> open_loadable(const llvm::MemoryBuffer& buf, const std::string& file)
	{
		auto object_file = llvm::object::ObjectFile::createObjectFile(buf.getMemBufferRef());

		if (!object_file)
		{
			refuse(file, "LLVM cannot read it: " + llvm::toString(object_file.takeError()));
			return nullptr;
		}

		if (const std::string why = incompatibility(**object_file); !why.empty())
		{
			refuse(file, why);
			return nullptr;
		}

		return std::move(*object_file);
	}
#else
	static std::unique_ptr<llvm::MemoryBuffer> load(const std::string& path)
	{
		if (fs::file cached{path + ".gz", fs::read})
		{
			const std::vector<u8> cached_data = cached.to_vector<u8>();

			if (cached_data.size() < 18) [[unlikely]] // gzip header + trailer
			{
				return nullptr;
			}

			std::unique_ptr<llvm::WritableMemoryBuffer> buf;

			// Get out size from trailer
			const u32 out_size = read_from_ptr<u32>(cached_data, cached_data.size() - 4);
			if (out_size != 0 && out_size <= cached_data.size() * 1032) // Check for impossible sizes
			{
				buf = llvm::WritableMemoryBuffer::getNewUninitMemBuffer(out_size);
			}

			if (!buf || !unzip(cached_data.data(), cached_data.size(), reinterpret_cast<u8*>(buf->getBufferStart()), out_size))
			{
				jit_log.error("LLVM: Failed to unzip module directly into the buffer: '%s'", path);

				// Try again with old unzip method
				const std::vector<u8> out = unzip(cached_data);
				if (out.empty())
				{
					jit_log.error("LLVM: Failed to unzip module: '%s'", path);
					return nullptr;
				}

				buf = llvm::WritableMemoryBuffer::getNewUninitMemBuffer(out.size());
				std::memcpy(buf->getBufferStart(), out.data(), out.size());
			}

			return buf;
		}

		if (fs::file cached{path, fs::read})
		{
			if (cached.size() == 0) [[unlikely]]
			{
				return nullptr;
			}

			auto buf = llvm::WritableMemoryBuffer::getNewUninitMemBuffer(cached.size());
			cached.read(buf->getBufferStart(), buf->getBufferSize());
			return buf;
		}

		return nullptr;
	}
#endif

	std::unique_ptr<llvm::MemoryBuffer> getObject(const llvm::Module* _module) override
	{
		std::string path = m_path;
		path.append(_module->getName().data());

#ifdef RPCS3_PLATFORM_PS5
		// RPCS3-PS5 (PS5SX3 TB9): MCJIT loads what this returns without asking (a fatal error when it is not loadable); nullptr makes it
		// compile the module instead.
		std::string file;

		if (auto buf = load(path, &file); buf && open_loadable(*buf, file))
#else
		if (auto buf = load(path))
#endif
		{
			jit_log.notice("LLVM: Loaded module: %s", _module->getName().data());
			return buf;
		}

		return nullptr;
	}
};

std::string jit_compiler::cpu(std::string_view _cpu)
{
	std::string m_cpu = std::string(_cpu);

	if (m_cpu.empty())
	{
		m_cpu = llvm::sys::getHostCPUName().str();

		if (m_cpu == "generic")
		{
			// Try to detect a best match based on other criteria
			m_cpu = fallback_cpu_detection();
		}

		if (m_cpu == "sandybridge" ||
			m_cpu == "ivybridge" ||
			m_cpu == "haswell" ||
			m_cpu == "broadwell" ||
			m_cpu == "skylake" ||
			m_cpu == "skylake-avx512" ||
			m_cpu == "cascadelake" ||
			m_cpu == "cooperlake" ||
			m_cpu == "cannonlake" ||
			m_cpu == "icelake" ||
			m_cpu == "icelake-client" ||
			m_cpu == "icelake-server" ||
			m_cpu == "tigerlake" ||
			m_cpu == "rocketlake" ||
			m_cpu == "alderlake" ||
			m_cpu == "raptorlake" ||
			m_cpu == "meteorlake")
		{
			// Downgrade if AVX is not supported by some chips
			if (!utils::has_avx())
			{
				m_cpu = "nehalem";
			}
		}

		if (m_cpu == "skylake-avx512" ||
			m_cpu == "cascadelake" ||
			m_cpu == "cooperlake" ||
			m_cpu == "cannonlake" ||
			m_cpu == "icelake" ||
			m_cpu == "icelake-client" ||
			m_cpu == "icelake-server" ||
			m_cpu == "tigerlake" ||
			m_cpu == "rocketlake")
		{
			// Downgrade if AVX-512 is disabled or not supported
			if (!utils::has_avx512())
			{
				m_cpu = "skylake";
			}
		}

		if (m_cpu == "znver1" && utils::has_clwb())
		{
			// Upgrade
			m_cpu = "znver2";
		}

		if ((m_cpu == "znver3" || m_cpu == "goldmont" || m_cpu == "alderlake" || m_cpu == "raptorlake" || m_cpu == "meteorlake") && utils::has_avx512_icl())
		{
			// Upgrade
			m_cpu = "icelake-client";
		}

		if (m_cpu == "goldmont" && utils::has_avx2())
		{
			// Upgrade
			m_cpu = "alderlake";
		}
	}

	return m_cpu;
}

std::string jit_compiler::triple1()
{
#if defined(_WIN32)
	return llvm::Triple::normalize(llvm::sys::getProcessTriple());
#elif defined(RPCS3_PLATFORM_PS5)
	// The console's own triple (x86_64-sie-ps5, the PS5 LLVM's host triple) would ask for the PlayStation
	// platform's conventions; RPCS3's code is plain x86-64 System V, which the PS5 shares, in ELF objects.
	return llvm::Triple::normalize("x86_64-unknown-linux-gnu");
#elif defined(__APPLE__) && defined(ARCH_X64)
	return llvm::Triple::normalize("x86_64-unknown-linux-gnu");
#elif (defined(__ANDROID__) || defined(__APPLE__)) && defined(ARCH_ARM64)
	return llvm::Triple::normalize("aarch64-unknown-linux-android"); // Set environment to android to reserve x18
#elif defined(__ANDROID__) && defined(ARCH_X64)
	return llvm::Triple::normalize("x86_64-unknown-linux-android");
#else
	return llvm::Triple::normalize(llvm::sys::getProcessTriple());
#endif
}

std::string jit_compiler::triple2()
{
#if defined(_WIN32) && defined(ARCH_X64)
	return llvm::Triple::normalize("x86_64-unknown-linux-gnu");
#elif defined(RPCS3_PLATFORM_PS5)
	return llvm::Triple::normalize("x86_64-unknown-linux-gnu"); // as triple1()
#elif defined(_WIN32) && defined(ARCH_ARM64)
	return llvm::Triple::normalize("aarch64-unknown-linux-gnu");
#elif defined(__APPLE__) && defined(ARCH_X64)
	return llvm::Triple::normalize("x86_64-unknown-linux-gnu");
#elif (defined(__ANDROID__) || defined(__APPLE__)) && defined(ARCH_ARM64)
	return llvm::Triple::normalize("aarch64-unknown-linux-android"); // Set environment to android to reserve x18
#elif defined(__ANDROID__) && defined(ARCH_X64)
	return llvm::Triple::normalize("x86_64-unknown-linux-android"); // Set environment to android to reserve x18
#else
	return llvm::Triple::normalize(llvm::sys::getProcessTriple());
#endif
}

bool jit_compiler::add_sub_disk_space(ssz space)
{
	if (space >= 0)
	{
		ensure(m_disk_space.fetch_add(space) < ~static_cast<usz>(space));
		return true;
	}

	return m_disk_space.fetch_op([sub_size = static_cast<usz>(0 - space)](usz& val)
	{
		if (val >= sub_size)
		{
			val -= sub_size;
			return true;
		}

		return false;
	}).second;
}

jit_compiler::jit_compiler(const std::unordered_map<std::string, u64>& _link, std::string_view _cpu, u32 flags, std::function<u64(const std::string&)> symbols_cement) noexcept
	: m_context(new llvm::LLVMContext)
	, m_cpu(cpu(_cpu))
{
	[[maybe_unused]] static const bool s_install_llvm_error_handler = []()
	{
		llvm::remove_fatal_error_handler();
		llvm::install_fatal_error_handler([](void*, const char* msg, bool)
		{
			const std::string_view out = msg ? msg : "";

			if (g_llvm_fatal_message)
			{
				*g_llvm_fatal_message = out;
				thread_ctrl::silent_exit();
			}

			fmt::throw_exception("LLVM Emergency Exit Invoked: '%s'", out);
		}, nullptr);

		return true;
	}();

	std::string result;

	auto null_mod = std::make_unique<llvm::Module> ("null_", *m_context);
	null_mod->setTargetTriple(llvm::Triple(jit_compiler::triple1()));

	std::unique_ptr<llvm::RTDyldMemoryManager> mem;

	if (_link.empty())
	{
		// Auxiliary JIT (does not use custom memory manager, only writes the objects)
		if (flags & 0x1)
		{
			mem = std::make_unique<MemoryManager1>(std::move(symbols_cement));
#ifdef RPCS3_PLATFORM_PS5
			if (flags & 0x4)
			{
				static_cast<MemoryManager1&>(*mem).m_code_prot = utils::protection::rw;
			}
#endif
		}
		else
		{
			mem = std::make_unique<MemoryManager2>(std::move(symbols_cement));
			null_mod->setTargetTriple(llvm::Triple(jit_compiler::triple2()));
		}
	}
	else
	{
		mem = std::make_unique<MemoryManager1>(std::move(symbols_cement));
	}

	std::vector<std::string> attributes;

#if defined(ARCH_ARM64)
	if (utils::has_sha3())
		attributes.push_back("+sha3");
	else
		attributes.push_back("-sha3");

	if (utils::has_dotprod())
		attributes.push_back("+dotprod");
	else
		attributes.push_back("-dotprod");

	// The recompilers emit i8mm intrinsics (e.g. ummla) gated on utils::has_i8mm().
	// The JIT target features must advertise i8mm too, otherwise the backend fails
	// with "Cannot select: intrinsic %llvm.aarch64.neon.ummla" whenever the resolved
	// -mcpu does not already imply it (e.g. the cortex-a78 fallback on Apple silicon).
	if (utils::has_i8mm())
		attributes.push_back("+i8mm");
	else
		attributes.push_back("-i8mm");

	if (utils::has_sve())
		attributes.push_back("+sve");
	else
		attributes.push_back("-sve");

	if (utils::has_sve2())
		attributes.push_back("+sve2");
	else
		attributes.push_back("-sve2");
#endif

	{
		m_engine.reset(llvm::EngineBuilder(std::move(null_mod))
			.setErrorStr(&result)
			.setEngineKind(llvm::EngineKind::JIT)
			.setMCJITMemoryManager(std::move(mem))
			.setOptLevel(llvm::CodeGenOptLevel::Aggressive)
			.setCodeModel(flags & 0x2 ? llvm::CodeModel::Large : llvm::CodeModel::Small)
#ifdef __APPLE__
			//.setCodeModel(llvm::CodeModel::Large)
#endif
			.setRelocationModel(llvm::Reloc::Model::PIC_)
			.setMAttrs(attributes)
			.setMCPU(m_cpu)
			.create());
	}

	if (!_link.empty())
	{
		for (auto&& [name, addr] : _link)
		{
			m_engine->updateGlobalMapping(name, addr);
		}
	}

	if (!_link.empty() || !(flags & 0x1))
	{
		m_engine->RegisterJITEventListener(llvm::JITEventListener::createIntelJITEventListener());
		m_engine->RegisterJITEventListener(new JITAnnouncer);
	}

	if (!m_engine)
	{
		fmt::throw_exception("LLVM: Failed to create ExecutionEngine: %s", result);
	}

	fs::device_stat stats{};

	if (fs::statfs(fs::get_cache_dir(), stats))
	{
		m_disk_space = stats.avail_free / 4;
	}
}

jit_compiler& jit_compiler::operator=(thread_state s) noexcept
{
	if (s == thread_state::destroying_context)
	{
		// Release resources explicitly
		m_engine.reset();
		m_context.reset();
	}

	return *this;
}

jit_compiler::~jit_compiler() noexcept
{
}

void jit_compiler::add(std::unique_ptr<llvm::Module> _module, const std::string& path)
{
	ObjectCache cache{path, this};
	m_engine->setObjectCache(&cache);

	const auto ptr = _module.get();
	m_engine->addModule(std::move(_module));
	m_engine->generateCodeForModule(ptr);
	m_engine->setObjectCache(nullptr);

	for (auto& func : ptr->functions())
	{
		// Delete IR to lower memory consumption
		func.deleteBody();
	}
}

bool jit_compiler::try_add(std::unique_ptr<llvm::Module> _module, const std::string& path, std::string& error)
{
	ObjectCache cache{path, this};
	m_engine->setObjectCache(&cache);

	const auto ptr = _module.get();
	m_engine->addModule(std::move(_module));

	if (!run_recoverable_llvm([&]()
	{
		m_engine->generateCodeForModule(ptr);
	}, error))
	{
		return false;
	}

	m_engine->setObjectCache(nullptr);

	for (auto& func : ptr->functions())
	{
		// Delete IR to lower memory consumption
		func.deleteBody();
	}

	return true;
}

void jit_compiler::add(std::unique_ptr<llvm::Module> _module)
{
	const auto ptr = _module.get();
	m_engine->addModule(std::move(_module));
	m_engine->generateCodeForModule(ptr);

	for (auto& func : ptr->functions())
	{
		// Delete IR to lower memory consumption
		func.deleteBody();
	}
}

bool jit_compiler::try_add(std::unique_ptr<llvm::Module> _module, std::string& error)
{
	const auto ptr = _module.get();
	m_engine->addModule(std::move(_module));

	if (!run_recoverable_llvm([&]()
	{
		m_engine->generateCodeForModule(ptr);
	}, error))
	{
		return false;
	}

	for (auto& func : ptr->functions())
	{
		// Delete IR to lower memory consumption
		func.deleteBody();
	}

	return true;
}

bool jit_compiler::add(const std::string& path)
{
#ifdef RPCS3_PLATFORM_PS5
	// PS5SX3: an object kept in memory for want of a file is needed for the last time here (AI-assisted)
	const struct forget_t { const std::string& path; ~forget_t() { ps5::jit_cache::forget_object(path); } } forget{path};
#endif

#ifdef RPCS3_PLATFORM_PS5
	// RPCS3-PS5 (PS5SX3 TB9): the object goes to RuntimeDyld only when load() found it whole and LLVM reads it as an object RuntimeDyld
	// takes; MCJIT::addObjectFile() has no way to refuse one but report_fatal_error(), which ended the title. load_object() made the same
	// tests for the objects that were there before ppu_initialize chose what to compile; this one reads what it has compiled since.
	auto cache = ObjectCache::load(path);

	if (!cache)
	{
		jit_log.error("ObjectCache: %s cannot be loaded: it is not there, or it was damaged (see above)", path);
		return false;
	}
#else
	auto cache = ObjectCache::load(path);

	if (!cache)
	{
		jit_log.error("ObjectCache: Failed to read file. (path='%s', error=%s)", path, fs::g_tls_error);
		return false;
	}
#endif

	return add(std::move(cache), path);
}

bool jit_compiler::add(std::unique_ptr<llvm::MemoryBuffer> object, const std::string& path)
{
	if (!object)
	{
		jit_log.error("ObjectCache: Failed to add nullptr object for file. (path='%s')", path);
		return false;
	}

#ifdef RPCS3_PLATFORM_PS5
	// load() takes "<path>.gz" first and "<path>" only where there is no such file; RPCS3 writes the first
	if (auto object_file = ObjectCache::open_loadable(*object, path + ".gz"))
	{
		m_engine->addObjectFile(llvm::object::OwningBinary<llvm::object::ObjectFile>(std::move(object_file), std::move(object)));
		jit_log.trace("ObjectCache: Successfully added %s", path);
		return true;
	}

	return false;
#else
	if (auto object_file = llvm::object::ObjectFile::createObjectFile(*object))
	{
		m_engine->addObjectFile(llvm::object::OwningBinary<llvm::object::ObjectFile>(std::move(*object_file), std::move(object)));
		jit_log.trace("ObjectCache: Successfully added %s", path);
		return true;
	}
	else
	{
		jit_log.error("ObjectCache: Adding failed: %s (%s)", path, llvm::toString(object_file.takeError()));
		return false;
	}
#endif
}

std::unique_ptr<llvm::MemoryBuffer> jit_compiler::load_object(const std::string& path)
{
#ifdef RPCS3_PLATFORM_PS5
	// RPCS3-PS5 (PS5SX3 TB9): a cached object counts only when it is whole and loadable (load() and open_loadable() delete the file
	// otherwise); nullptr puts the module in ppu_initialize's workload, so it is compiled again as if it had never been cached.
	std::string file;

	if (auto cache = ObjectCache::load(path, &file); cache && ObjectCache::open_loadable(*cache, file))
	{
		return cache;
	}

	return nullptr;
#else
	if (auto cache = ObjectCache::load(path))
	{
		if (auto object_file = llvm::object::ObjectFile::createObjectFile(*cache))
		{
			return cache;
		}
		else
		{
			llvm::consumeError(object_file.takeError());
		}

		if (fs::remove_file(path))
		{
			jit_log.error("ObjectCache: Removed damaged file: %s", path);
		}
	}

	return nullptr;
#endif
}

void jit_compiler::update_global_mapping(const std::string& name, u64 addr)
{
	m_engine->updateGlobalMapping(name, addr);
}

void jit_compiler::fin()
{
	m_engine->finalizeObject();
}

bool jit_compiler::try_fin(std::string& error)
{
	return run_recoverable_llvm([&]()
	{
		m_engine->finalizeObject();
	}, error);
}

u64 jit_compiler::get(const std::string& name)
{
	return m_engine->getGlobalValueAddress(name);
}

const char * fallback_cpu_detection()
{
#if defined(ARCH_X64)
	// If we got here we either have a very old and outdated CPU or a new CPU that has not been seen by LLVM yet.
	const std::string brand = utils::get_cpu_brand();
	const auto family = utils::get_cpu_family();
	const auto model = utils::get_cpu_model();

	jit_log.error("CPU wasn't identified by LLVM, brand = %s, family = 0x%x, model = 0x%x", brand, family, model);

	if (brand.starts_with("AMD"))
	{
		switch (family)
		{
		case 0x10:
		case 0x12: // Unimplemented in LLVM
			return "amdfam10";
		case 0x15:
			// Bulldozer class, includes piledriver, excavator, steamroller, etc
			return utils::has_avx2() ? "bdver4" : "bdver1";
		case 0x17:
		case 0x18:
			// No major differences between znver1 and znver2, return the lesser
			return "znver1";
		case 0x19:
			// Models 0-Fh are zen3 as are 20h-60h. The rest we can assume are zen4
			return ((model >= 0x20 && model <= 0x60) || model < 0x10) ? "znver3" : "znver4";
		case 0x1a:
			// Only one generation in family 1a so far, zen5, which we do not support yet.
			// Return zen4 as a workaround until the next LLVM upgrade.
			return "znver4";
		default:
			// Safest guesses
			return utils::has_avx512() ? "znver4" :
			       utils::has_avx2()   ? "znver1" :
			       utils::has_avx()    ? "bdver1" :
			                             "nehalem";
		}
	}
	else if (brand.find("Intel") != std::string::npos)
	{
		if (!utils::has_avx())
		{
			return "nehalem";
		}
		if (!utils::has_avx2())
		{
			return "ivybridge";
		}
		if (!utils::has_avx512())
		{
			return "skylake";
		}
		if (utils::has_avx512_icl())
		{
			return "cannonlake";
		}
		return "icelake-client";
	}
	else if (brand.starts_with("VirtualApple"))
	{
		// No AVX. This will change in MacOS 15+, at which point we may revise this.
		return utils::has_avx() ? "haswell" : "nehalem";
	}

#elif defined(ARCH_ARM64)
#ifdef ANDROID
	static std::string s_result = []() -> std::string
	{
		std::string result = aarch64::get_cpu_name();
		if (result.empty())
		{
			return "cortex-a78";
		}

		std::transform(result.begin(), result.end(), result.begin(), utils::tolower<char>);
		return result;
	}();

	return s_result.c_str();
#else
	// TODO: Read the data from /proc/cpuinfo. ARM CPU registers are not accessible from usermode.
	// This will be a pain when supporting snapdragon on windows but we'll cross that bridge when we get there.
	// Require at least armv8-2a. Older chips are going to be useless anyway.
	return "cortex-a78";
#endif
#endif

	// Failed to guess, use generic fallback
	return "generic";
}

#endif // LLVM_AVAILABLE
