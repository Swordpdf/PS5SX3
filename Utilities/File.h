#pragma once // No BOM and only basic ASCII in this header, or a neko will die

#include "util/serialization.hpp"
#include "util/types.hpp"
#include "util/shared_ptr.hpp"
#include "bit_set.h"

#include <memory>
#include <string>
#include <vector>
#include <algorithm>

namespace fs
{
#ifdef _WIN32
	static constexpr auto& delim = "/\\";
	static constexpr auto& wdelim = L"/\\";
	using native_handle = void*;
#else
	static constexpr auto& delim = "/";
	static constexpr auto& wdelim = L"/";
	using native_handle = int;
#endif

	// File open mode flags
	enum class open_mode : u32
	{
		read,
		write,
		append,
		create,
		trunc,
		excl,
		lock,
		unread,
		isfile,

		__bitset_enum_max
	};

	constexpr auto read    = +open_mode::read; // Enable reading
	constexpr auto write   = +open_mode::write; // Enable writing
	constexpr auto append  = +open_mode::append; // Always append to the end of the file
	constexpr auto create  = +open_mode::create; // Create file if it doesn't exist
	constexpr auto trunc   = +open_mode::trunc; // Clear opened file if it's not empty
	constexpr auto excl    = +open_mode::excl; // Failure if the file already exists (used with `create`)
	constexpr auto lock    = +open_mode::lock; // Prevent opening the file more than once
	constexpr auto unread  = +open_mode::unread; // Aggressively prevent reading the opened file (do not use)
	constexpr auto isfile  = +open_mode::isfile; // Ensure valid fs::file handle is not of directory

	constexpr auto write_new = write + create + excl;
	constexpr auto rewrite = write + create + trunc;

	// File seek mode
	enum class seek_mode : u32
	{
		seek_set,
		seek_cur,
		seek_end,
	};

	constexpr auto seek_set = seek_mode::seek_set; // From beginning
	constexpr auto seek_cur = seek_mode::seek_cur; // From current position
	constexpr auto seek_end = seek_mode::seek_end; // From end

	// File attributes (TODO)
	struct stat_t
	{
		bool is_directory = false;
		bool is_symlink = false;
		bool is_writable = false;
		u64 size = 0;
		s64 atime = 0;
		s64 mtime = 0;
		s64 ctime = 0;

		using enable_bitcopy = std::true_type;

		constexpr bool operator==(const stat_t&) const = default;
	};

	static_assert(utils::Bitcopy<stat_t>);

	// Helper, layout is equal to iovec struct
	struct iovec_clone
	{
		const void* iov_base;
		usz iov_len;
	};

	struct file_id
	{
		std::string type;
		std::vector<u8> data;

		explicit operator bool() const;
		bool is_mirror_of(const file_id&) const;
		bool is_coherent_with(const file_id&) const;
	};

	// File handle base
	struct file_base
	{
		virtual ~file_base();

		[[noreturn]] virtual stat_t get_stat();
		virtual void sync();
		virtual bool trunc(u64 length) = 0;
		virtual u64 read(void* buffer, u64 size) = 0;
		virtual u64 read_at(u64 offset, void* buffer, u64 size) = 0;
		virtual u64 write(const void* buffer, u64 size) = 0;
		virtual u64 seek(s64 offset, seek_mode whence) = 0;
		virtual u64 size() = 0;
		virtual native_handle get_handle();
		virtual file_id get_id();
		virtual u64 write_gather(const iovec_clone* buffers, u64 buf_count);
		virtual void release()
		{
		}
#ifdef RPCS3_PLATFORM_PS5
		// Coalesce this file's writes into buffers of `bytes` (0 = stop); only plain host files do (see File.cpp)
		virtual void buffer_writes(u64 /*bytes*/)
		{
		}
#endif
	};

	// Directory entry (TODO)
	struct dir_entry : stat_t
	{
		std::string name{};

		dir_entry()
			: stat_t{}
		{
		}

		using enable_bitcopy = std::false_type;
	};

	static_assert(!utils::Bitcopy<dir_entry>);

	// Directory handle base
	struct dir_base
	{
		virtual ~dir_base();

		virtual bool read(dir_entry&) = 0;
		virtual void rewind() = 0;
	};

	// Device information
	struct device_stat
	{
		u64 block_size;
		u64 total_size;
		u64 total_free; // Total size of free space
		u64 avail_free; // Free space available to unprivileged user
	};

	// Virtual device
	struct device_base
	{
		std::string fs_prefix;

		device_base();
		virtual ~device_base();

		virtual bool stat(const std::string& path, stat_t& info) = 0;
		virtual bool statfs(const std::string& path, device_stat& info) = 0;
		virtual bool remove_dir(const std::string& path);
		virtual bool create_dir(const std::string& path);
		virtual bool create_symlink(const std::string& path);
		virtual bool rename(const std::string& from, const std::string& to);
		virtual bool remove(const std::string& path);
		virtual bool trunc(const std::string& path, u64 length);
		virtual bool utime(const std::string& path, s64 atime, s64 mtime);

		virtual std::unique_ptr<file_base> open(const std::string& path, bs_t<open_mode> mode) = 0;
		virtual std::unique_ptr<dir_base> open_dir(const std::string& path) = 0;
	};

	[[noreturn]] void xnull(std::source_location);
	[[noreturn]] void xfail(std::source_location);
	[[noreturn]] void xovfl();

	constexpr struct pod_tag_t{} pod_tag;

	// Get virtual device for specified path (nullptr for real path)
	shared_ptr<device_base> get_virtual_device(const std::string& path);

	// Set virtual device with specified name (nullptr for deletion)
	shared_ptr<device_base> set_virtual_device(const std::string& name, shared_ptr<device_base> device);

	// Try to get parent directory
	std::string_view get_parent_dir_view(std::string_view path, u32 parent_level = 1);

	// String (typical use) version
	inline std::string get_parent_dir(std::string_view path, u32 parent_level = 1)
	{
		return std::string{get_parent_dir_view(path, parent_level)};
	}

	// Return "path" plus an ending delimiter (if missing) if "path" is an existing directory. Otherwise, an empty string
	std::string get_path_if_dir(const std::string& path);

	// Check whether the path is the bare name of a drive (e.g. "E:"), that is a root path whose trailing delimiter was
	// trimmed: such a path does not point to the root of the drive but to the current directory of that drive, so the
	// delimiter must be restored before using or storing it.
	// NOTE: always false on the other platforms, where a name ending with ':' is a regular path component
	inline bool is_drive_name([[maybe_unused]] std::string_view path)
	{
#ifdef _WIN32
		return !path.empty() && path.back() == ':';
#else
		return false;
#endif
	}

	// Get file information
	bool get_stat(const std::string& path, stat_t& info);

	// Check whether a file or a directory exists (not recommended, use is_file() or is_dir() instead)
	bool exists(const std::string& path);

	// Check whether the file exists and is NOT a directory
	bool is_file(const std::string& path);

	// Check whether the directory exists and is NOT a file
	bool is_dir(const std::string& path);

	// Check whether the path points to an existing symlink
	bool is_symlink(const std::string& path);

	// Check whether the path points to a raw device (e.g. "\\.\E:" on Windows, "/dev/sr0" on Linux, "/dev/rdisk2" on macOS)
	bool is_optical_raw_device(const std::string& path);

	// Check whether the path points to an optical drive or to a mounted disc image (either the raw device itself or the
	// mount point of the disc/image). If so, provide the raw device in "raw_device" if requested
	bool get_optical_raw_device(const std::string& path, std::string* raw_device = nullptr);

	// Get filesystem information
	bool statfs(const std::string& path, device_stat& info);

	// Delete empty directory
	bool remove_dir(const std::string& path);

	// Create directory
	bool create_dir(const std::string& path);

	// Create directories
	bool create_path(const std::string& path);

	// Create symbolic link
	bool create_symlink(const std::string& path, const std::string& target);

	// Rename (move) file or directory
	bool rename(const std::string& from, const std::string& to, bool overwrite);

	// Copy file contents
	bool copy_file(const std::string& from, const std::string& to, bool overwrite);

	// Delete file
	bool remove_file(const std::string& path);

	// Change file size (possibly appending zeros)
	bool truncate_file(const std::string& path, u64 length);

	// Set file access/modification time
	bool utime(const std::string& path, s64 atime, s64 mtime);

	// Synchronize filesystems (TODO)
	void sync();

#ifdef RPCS3_PLATFORM_PS5
	// Writes out the data that files with buffered writes (fs::file::buffer_writes) still hold: the path functions that could see
	// a file's state (its size, whether it exists, its contents through another handle) call this first.
	void flush_buffered_writes();

	// RPCS3-PS5 (PS5SX3 TB12): another process that makes some of the title's file calls for it. The console slows a title's own calls
	// under its folder down once it has written ~1.3 GiB (each create, close with a buffer to write out, rename and mkdir ~1 s, data at
	// ~0.5 MiB/s; Devil May Cry 4's game-data install ~3 h), not another process's: the PS5SX3 Helper's write service
	// (ps5/filesystem/ps5_install_writer.h, title_files()) is set here at run time. For a file opened for writing (not append, lock or
	// unread) under the path it covers: create/trunc/excl at the opening, every write-buffer flush, every write of remote_min bytes or more
	// and sync() go to it, at the file's position (which moves past what it wrote); fs::create_dir (parent there, folder not) and
	// fs::rename (overwrite, or the target not there) too. Whatever it does not do (a failure of any kind) the title does itself, as
	// before, so the errors stay the file system's own.
	// PS5SX3 TB13: a call it makes ends exactly as the title's own would (TB12's opening could leave a file made there and the title's own
	// O_EXCL then failing with EEXIST, which fs::pending_file retries forever: inFamous's game data, ~75 helper creations a second); its
	// calls never wait long, and none while the emulator stops (ps5::install::title_files_stop()). Opening a file that is there without
	// truncating it is the title's own call (nothing slow to take); its big writes may still go there.
	class remote_writer
	{
	public:
		static constexpr u64 remote_min = 64 * 1024;

		enum : u32
		{
			open_create = 1,
			open_trunc = 2,
			open_excl = 4,
		};

		virtual ~remote_writer() = default;

		// Whether `path` is one it may take (cheap: no call to the other process).
		virtual bool covers(const std::string& path) = 0;

		// Opens `path` for writing over there (flags: open_*, which it makes there: the title then opens the file without them). Without
		// flags, the file is one the title has open already (`dev`/`ino`: its descriptor's fstat), taken only while the file at the path is
		// still that one. A number (never 0) for the calls below, or 0 when it did not open it: then `unknown` says whether the call ended
		// without an answer (a timeout, the emulator stopping), when the creation or truncation may have been made all the same.
		virtual u64 open(const std::string& path, u32 flags, u64 dev, u64 ino, bool& unknown) = 0;

		// The title's descriptor of a file open() made (its fstat): a later opening of it over a new connection checks against it.
		virtual void identify(u64 file, u64 dev, u64 ino) = 0;

		// Writes `size` bytes at `offset`: the bytes it confirmed written, in order from the first (those are in the file); the caller
		// writes the rest.
		virtual u64 write(u64 file, u64 offset, const void* data, u64 size) = 0;

		virtual bool sync(u64 file) = 0;

		// Never waits for the other process.
		virtual void close(u64 file) = 0;

		// The folder (its parent is there, it is not): true when it was made there (or the call ended without an answer and the folder is
		// there now).
		virtual bool create_dir(const std::string& path) = 0;

		// rename(2) over there: true when it was done (or the call ended without an answer and `from` is gone, `to` there).
		virtual bool rename(const std::string& from, const std::string& to) = 0;
	};

	// Sets the one in use (null: none). It must live until the program ends.
	void set_remote_writer(remote_writer* writer);
	remote_writer* get_remote_writer();

	// RPCS3-PS5 (PS5SX3 TB18.9): TB17's way for the game that runs (ps5.yml's "Title Folder Writes", a list of title IDs: set when such a game
	// boots, cleared when the emulator stops; ps5/platform/ps5_title_folder_writes.h). While it is on, fs::create_dir and fs::rename without
	// overwrite are always the title's own calls, never the remote writer's, as up to TB18 (TB18.1 sent them there: on some consoles the title
	// then did not see what the helper had made); renames that may replace their target and the files' openings and writes still go there.
	void set_title_folder_writes(bool own);
	bool title_folder_writes();
#endif

#ifdef RPCS3_PLATFORM_PS5
	// RPCS3-PS5 (PS5SX3 TB11): a full storage is not fatal for a cache file. A write the file system refuses for want of space (ENOSPC,
	// EDQUOT) ends the emulator in fs::file's writes ("Verification failed" in write_direct and write_gather: a TB10 GTA IV run ended so while
	// writing a cache). While one of these is alive on a thread, such a write returns short instead (and the writes "unconditionally" below do not
	// end it either), with g_tls_error nospace, and full() says
	// a write in its time found the storage full: the shader cache (Emu/RSX/rsx_cache.h), the PPU recompiler's objects (Utilities/JITLLVM.cpp)
	// and the SPU cache (Emu/Cell/SPUCommonRecompiler.cpp) use one, leave the file out, and the game goes on (ps5/filesystem/ps5_cache_full.h
	// tells the person once).
	// PS5SX3: fs::write_file and fs::pending_file hold one too: they have a way to say that a file was not written (false), and the file that
	// was there before stays whole (1.0: 29 reports of 22 consoles with a full drive ended in one of the two: the library scan at every start, a
	// game's settings file at its start, PARAM.SFO, trophies). Every other write is as before. (AI-assisted)
	class cache_writes
	{
	public:
		cache_writes() noexcept
			: m_hits(s_hits)
		{
			s_depth++;
		}

		~cache_writes()
		{
			s_depth--;
		}

		cache_writes(const cache_writes&) = delete;
		cache_writes& operator=(const cache_writes&) = delete;

		// A write on this thread found the storage full since this one was made.
		bool full() const noexcept
		{
			return s_hits != m_hits;
		}

		// For fs::file's writes: whether a refused write may return short, and that one did.
		static bool active() noexcept
		{
			return s_depth != 0;
		}

		static void hit() noexcept
		{
			s_hits++;
		}

		// PS5SX3 TB16.5: how many writes on this thread found the storage full under a scope (fs::write_file: a file cut short so is a
		// failure, not a file that was written).
		static u32 hit_count() noexcept
		{
			return s_hits;
		}

		// For fs::file's writes that end the emulator when they come short ("Write ... unconditionally", xfail): a scope is alive and the
		// last error is nospace (File.cpp: g_tls_error is declared below).
		static bool short_write_ok() noexcept;

	private:
		u32 m_hits;
		static inline thread_local u32 s_depth = 0;
		static inline thread_local u32 s_hits = 0;
	};
#endif

	class file final
	{
		std::unique_ptr<file_base> m_file{};

	public:
		// Default constructor
		file() = default;

		// Open file with specified mode
		explicit file(const std::string& path, bs_t<open_mode> mode = ::fs::read);

		file(std::unique_ptr<file_base>&& ptr) : m_file(std::move(ptr)) {}

		static file from_native_handle(native_handle handle);

		// Open memory for read
		explicit file(const void* ptr, usz size);

		// Open file with specified args (forward to constructor)
		template <typename... Args>
		bool open(Args&&... args)
		{
			m_file.reset();
			*this = fs::file(std::forward<Args>(args)...);
			return m_file.operator bool();
		}

		// Check whether the handle is valid (opened file)
		explicit operator bool() const
		{
			return m_file.operator bool();
		}

		// Close the file explicitly
		void close()
		{
			m_file.reset();
		}

#ifdef RPCS3_PLATFORM_PS5
		// PS5: this file collects small writes into buffers of `bytes` and writes them out in one piece (0 = off). Any other
		// use of the file, and of its path, writes out what waits first. Only plain host files take it; others ignore it.
		void buffer_writes(u64 bytes) const
		{
			if (m_file)
			{
				m_file->buffer_writes(bytes);
			}
		}
#endif

		void reset(std::unique_ptr<file_base>&& ptr)
		{
			m_file = std::move(ptr);
		}

		void release_handle()
		{
			if (m_file)
			{
				release()->release();
			}
		}

		std::unique_ptr<file_base> release()
		{
			return std::exchange(m_file, nullptr);
		}

		// Change file size (possibly appending zero bytes)
		bool trunc(u64 length, std::source_location src_loc = std::source_location::current()) const
		{
			if (!m_file) xnull(src_loc);
			return m_file->trunc(length);
		}

		// Get file information
		stat_t get_stat(std::source_location src_loc = std::source_location::current()) const
		{
			if (!m_file) xnull(src_loc);
			return m_file->get_stat();
		}

		// Sync file buffers
		void sync(std::source_location src_loc = std::source_location::current()) const
		{
			if (!m_file) xnull(src_loc);
			return m_file->sync();
		}

		// Check if the handle is capable of reading (size * type_size) of bytes at the time of calling
		bool strict_read_check(u64 offset, u64 size, u64 type_size) const;

		// Read the data from the file and return the amount of data written in buffer
		u64 read(void* buffer, u64 count, std::source_location src_loc = std::source_location::current()) const
		{
			if (!m_file) xnull(src_loc);
			return m_file->read(buffer, count);
		}

		// Read the data from the file at specified offset in thread-safe manner
		u64 read_at(u64 offset, void* buffer, u64 count, std::source_location src_loc = std::source_location::current()) const
		{
			if (!m_file) xnull(src_loc);
			return m_file->read_at(offset, buffer, count);
		}

		// Write the data to the file and return the amount of data actually written
		u64 write(const void* buffer, u64 count, std::source_location src_loc = std::source_location::current()) const
		{
			if (!m_file) xnull(src_loc);
			return m_file->write(buffer, count);
		}

		// Change current position, returns resulting position
		u64 seek(s64 offset, seek_mode whence = seek_set, std::source_location src_loc = std::source_location::current()) const
		{
			if (!m_file) xnull(src_loc);
			return m_file->seek(offset, whence);
		}

		// Get file size
		u64 size(std::source_location src_loc = std::source_location::current()) const
		{
			if (!m_file) xnull(src_loc);
			return m_file->size();
		}

		// Get current position
		u64 pos(std::source_location src_loc = std::source_location::current()) const
		{
			if (!m_file) xnull(src_loc);
			return m_file->seek(0, seek_cur);
		}

		// Write std::basic_string unconditionally
		template <typename T> requires (std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>)
		const file& write(const std::basic_string<T>& str, std::source_location src_loc = std::source_location::current()) const
		{
#ifdef RPCS3_PLATFORM_PS5
			if (write(str.data(), str.size() * sizeof(T), src_loc) != str.size() * sizeof(T) && !cache_writes::short_write_ok()) xfail(src_loc); // PS5SX3 TB11: a cache file on a full storage
#else
			if (write(str.data(), str.size() * sizeof(T), src_loc) != str.size() * sizeof(T)) xfail(src_loc);
#endif
			return *this;
		}

		// Write POD unconditionally
		template <typename T> requires (std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>)
		const file& write(const T& data, std::source_location src_loc = std::source_location::current()) const
		{
#ifdef RPCS3_PLATFORM_PS5
			if (write(std::addressof(data), sizeof(T), src_loc) != sizeof(T) && !cache_writes::short_write_ok()) xfail(src_loc); // PS5SX3 TB11: a cache file on a full storage
#else
			if (write(std::addressof(data), sizeof(T), src_loc) != sizeof(T)) xfail(src_loc);
#endif
			return *this;
		}

		// Write POD std::vector unconditionally
		template <typename T> requires (std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>)
		const file& write(const std::vector<T>& vec, std::source_location src_loc = std::source_location::current()) const
		{
#ifdef RPCS3_PLATFORM_PS5
			if (write(vec.data(), vec.size() * sizeof(T), src_loc) != vec.size() * sizeof(T) && !cache_writes::short_write_ok()) xfail(src_loc); // PS5SX3 TB11: a cache file on a full storage
#else
			if (write(vec.data(), vec.size() * sizeof(T), src_loc) != vec.size() * sizeof(T)) xfail(src_loc);
#endif
			return *this;
		}

		// Read std::basic_string
		template <typename T> requires (std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>)
		bool read(std::basic_string<T>& str, usz _size = umax, std::source_location src_loc = std::source_location::current()) const
		{
			if (!m_file) xnull(src_loc);

			if (_size != umax)
			{
				// If _size arg is too high std::bad_alloc may happen during resize and then we cannot error check
				if ((_size >= 0x10'0000 / sizeof(T)) && !strict_read_check(pos(), _size, sizeof(T)))
				{
					return false;
				}

				str.resize(_size);
			}

			return read(str.data(), sizeof(T) * str.size(), src_loc) == sizeof(T) * str.size();
		}

		// Read POD, sizeof(T) is used
		template <typename T> requires (std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>)
		bool read(T& data,
			pod_tag_t = pod_tag, std::source_location src_loc = std::source_location::current()) const
		{
			return read(std::addressof(data), sizeof(T), src_loc) == sizeof(T);
		}

		// Read POD std::vector
		template <typename T> requires (std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>)
		bool read(std::vector<T>& vec, usz _size = umax, bool use_offs = false, usz offset = umax, std::source_location src_loc = std::source_location::current()) const
		{
			if (!m_file) xnull(src_loc);

			if (_size != umax)
			{
				// If _size arg is too high std::bad_alloc may happen during resize and then we cannot error check
				if ((_size >= 0x10'0000 / sizeof(T)) && !strict_read_check(use_offs ? offset : pos(), _size, sizeof(T)))
				{
					return false;
				}

				vec.resize(_size);
			}

			if (use_offs)
			{
				return read_at(offset, vec.data(), sizeof(T) * vec.size(), src_loc) == sizeof(T) * vec.size();
			}

			return read(vec.data(), sizeof(T) * vec.size(), src_loc) == sizeof(T) * vec.size();
		}

		// Read POD (experimental)
		template <typename T> requires (std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>)
		T read(pod_tag_t = pod_tag, std::source_location src_loc = std::source_location::current()) const
		{
			T result;
			if (!read(result, pod_tag, src_loc)) xfail(src_loc);
			return result;
		}

		// Read full file to std::basic_string
		template <typename T = char>
		std::basic_string<T> to_string(std::source_location src_loc = std::source_location::current()) const
		{
			std::basic_string<T> result;
			result.resize(size() / sizeof(T));
			seek(0);
			if (!read(result, result.size(), src_loc)) xfail(src_loc);
			return result;
		}

		// Read full file to std::vector
		template<typename T> requires (std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>)
		std::vector<T> to_vector(std::source_location src_loc = std::source_location::current()) const
		{
			std::vector<T> result;
			result.resize(size() / sizeof(T));
			if (!read(result, result.size(), true, 0, src_loc)) xfail(src_loc);
			return result;
		}

		// Get native handle if available
		native_handle get_handle() const;

		// Get file ID information (custom ID)
		file_id get_id() const;

		// Gathered write
		u64 write_gather(const iovec_clone* buffers, u64 buf_count, std::source_location src_loc = std::source_location::current()) const
		{
			if (!m_file) xnull(src_loc);
			return m_file->write_gather(buffers, buf_count);
		}
	};

	// Enable sparse-file semantics when required by the host platform.
	bool set_sparse(const file& file);

	class dir final
	{
		std::unique_ptr<dir_base> m_dir{};

	public:
		dir() = default;

		// Open dir handle
		explicit dir(const std::string& path) noexcept
		{
			open(path);
		}

		// Open specified directory
		bool open(const std::string& path);

		// Check whether the handle is valid (opened directory)
		explicit operator bool() const noexcept
		{
			return m_dir.operator bool();
		}

		// Close the directory explicitly
		void close()
		{
			m_dir.reset();
		}

		void reset(std::unique_ptr<dir_base>&& ptr)
		{
			m_dir = std::move(ptr);
		}

		std::unique_ptr<dir_base> release()
		{
			return std::move(m_dir);
		}

		// Get next directory entry
		bool read(dir_entry& out, std::source_location src_loc = std::source_location::current()) const
		{
			if (!m_dir) xnull(src_loc);
			return m_dir->read(out);
		}

		// Reset to the beginning
		void rewind(std::source_location src_loc = std::source_location::current()) const
		{
			if (!m_dir) xnull(src_loc);
			return m_dir->rewind();
		}

		class iterator
		{
			const dir* m_parent;
			dir_entry m_entry{};

		public:
			enum class mode
			{
				from_first,
				from_current
			};

			iterator(const dir* parent, mode mode_ = mode::from_first) noexcept
				: m_parent(parent)
			{
				if (!m_parent)
				{
					return;
				}

				if (mode_ == mode::from_first)
				{
					m_parent->rewind();
				}

				if (!m_parent->read(m_entry))
				{
					m_parent = nullptr;
				}
			}

			iterator(const iterator&) = default;

			iterator(iterator&&) = default;

			iterator& operator=(const iterator&) = default;

			iterator& operator=(iterator&&) = default;

			dir_entry& operator *()
			{
				return m_entry;
			}

			iterator& operator++()
			{
				*this = {m_parent, mode::from_current};
				return *this;
			}

			iterator operator++(int)
			{
				iterator old = *this;
				*this = {m_parent, mode::from_current};
				return old;
			}

			bool operator !=(const iterator& rhs) const
			{
				return m_parent != rhs.m_parent;
			}
		};

		iterator begin() const
		{
			return {m_dir ? this : nullptr};
		}

		iterator end() const
		{
			return {nullptr};
		}
	};

	// Get executable path
	std::string get_executable_path();

	// Get executable containing directory
	std::string get_executable_dir();

	// Get configuration directory. Set get_config_subdirectory to true to get the nested config dir on windows.
	const std::string& get_config_dir(bool get_config_subdirectory = false);

	// Get common cache directory
	const std::string& get_cache_dir();

	// Get common log directory
	const std::string& get_log_dir();

	// Temporary directory
	const std::string& get_temp_dir();

	std::string generate_neighboring_path(std::string_view source, u64 seed);

	// Unique pending file creation destined to be renamed to the destination file
	struct pending_file
	{
		fs::file file{};

		// This is meant to modify files atomically, overwriting is likely
		bool commit(bool overwrite = true);
		bool open(std::string_view path);

		pending_file() noexcept = default;

		pending_file(std::string_view path) noexcept
		{
			open(path);
		}

		pending_file(const pending_file&) = delete;
		pending_file& operator=(const pending_file&) = delete;
		~pending_file();

		const std::string& get_temp_path() const
		{
			return m_path;
		}

	private:
		std::string m_path{}; // Pending file path
		std::string m_dest{}; // Destination file path
#ifdef RPCS3_PLATFORM_PS5
		cache_writes m_full_storage_is_told{}; // PS5SX3: commit() says false after a write that a full storage refused (AI-assisted)
		u32 m_full_before = 0;                 // cache_writes::hit_count() when the file was opened
#endif
	};

	// Delete directory and all its contents recursively
	bool remove_all(const std::string& path, bool remove_root = true, bool is_no_dir_ok = false);

	// Get size of all files recursively
	u64 get_dir_size(const std::string& path, u64 rounding_alignment = 1, atomic_t<bool>* cancel_flag = nullptr);

	enum class error : uint
	{
		ok = 0,

		inval,
		noent,
		exist,
		acces,
		notempty,
		readonly,
		isdir,
		notdir,
		toolong,
		nospace,
		xdev,
		unknown
	};

	// Error code returned
	extern thread_local error g_tls_error;

	template <typename T>
	struct container_stream final : file_base
	{
		// T can be a reference, but this is not recommended
		using value_type = typename std::remove_reference_t<T>::value_type;

		T obj;
		u64 pos;

		container_stream(T&& obj, const stat_t& init_stat = {})
			: obj(std::forward<T>(obj))
			, pos(0)
			, m_stat(init_stat)
		{
		}

		~container_stream() override
		{
		}

		bool trunc(u64 length) override
		{
			obj.resize(length);
			update_time(true);
			return true;
		}

		u64 read(void* buffer, u64 size) override
		{
			const u64 end = obj.size();

			if (pos < end)
			{
				// Get readable size
				if (const u64 max = std::min<u64>(size, end - pos))
				{
					std::copy(obj.cbegin() + pos, obj.cbegin() + pos + max, static_cast<value_type*>(buffer));
					pos = pos + max;
					update_time();
					return max;
				}
			}

			return 0;
		}

		u64 read_at(u64 offset, void* buffer, u64 size) override
		{
			const u64 end = obj.size();

			if (offset < end)
			{
				// Get readable size
				if (const u64 max = std::min<u64>(size, end - offset))
				{
					std::copy(obj.cbegin() + offset, obj.cbegin() + offset + max, static_cast<value_type*>(buffer));
					update_time();
					return max;
				}
			}

			return 0;
		}

		u64 write(const void* buffer, u64 size) override
		{
			const u64 old_size = obj.size();

			if (old_size + size < old_size || pos + size < pos)
			{
				xovfl();
			}

			if (pos > old_size)
			{
			 	// Reserve memory
				obj.reserve(pos + size);

				// Fill gap if necessary (default-initialized)
				obj.resize(pos);
			}

			const auto src = static_cast<const value_type*>(buffer);

			// Overwrite existing part
			const u64 overlap = std::min<u64>(obj.size() - pos, size);
			std::copy(src, src + overlap, obj.begin() + pos);

			// Append new data
			obj.insert(obj.end(), src + overlap, src + size);
			pos += size;

			if (size) update_time(true);
			return size;
		}

		u64 seek(s64 offset, seek_mode whence) override
		{
			const s64 new_pos =
				whence == fs::seek_set ? offset :
				whence == fs::seek_cur ? offset + pos :
				whence == fs::seek_end ? offset + size() : -1;

			if (new_pos < 0)
			{
				fs::g_tls_error = fs::error::inval;
				return -1;
			}

			pos = new_pos;
			return pos;
		}

		u64 size() override
		{
			return obj.size();
		}

		stat_t get_stat() override
		{
			return m_stat;
		}

	private:
		stat_t m_stat{};

		void update_time(bool write = false)
		{
			// TODO: Accurate timestamps
			m_stat.atime++;

			if (write)
			{
				m_stat.mtime++;
				m_stat.mtime = std::max(m_stat.atime, m_stat.mtime);
				m_stat.ctime = m_stat.mtime;
			}
		}
	};

	template <typename T>
	file make_stream(T&& container = T{}, const stat_t& stat = stat_t{})
	{
		file result;
		result.reset(std::make_unique<container_stream<T>>(std::forward<T>(container), stat));
		return result;
	}

	template <bool Flush = false, typename... Args>
	bool write_file(const std::string& path, bs_t<fs::open_mode> mode, const Args&... args)
	{
		// Always use write flag, remove read flag
		if (fs::file f{path, mode + fs::write - fs::read})
		{
#ifdef RPCS3_PLATFORM_PS5
			// PS5SX3 TB16.5: under fs::cache_writes a write the full storage refused returns short: the file is not written then (a
			// caller that writes a temporary file and renames it over the old one keeps the old one, not a file cut short).
			// PS5SX3: here always (cache_writes, above). (AI-assisted)
			const cache_writes full_storage_is_told;
			const u32 full_before = cache_writes::hit_count();
#endif
			if constexpr (sizeof...(args) == 2u && (std::is_pointer_v<Args> || ...))
			{
				// Specialization for [const void*, usz] args
				f.write(args...);
			}
			else
			{
				// Write args sequentially
				(f.write(args), ...);
			}

			if constexpr (Flush)
			{
				f.sync();
			}

#ifdef RPCS3_PLATFORM_PS5
			if (cache_writes::hit_count() != full_before)
			{
				g_tls_error = error::nospace;
				return false;
			}
#endif
			return true;
		}

		return false;
	}

	file make_gather(std::vector<file>);

	stx::generator<dir_entry&> list_dir_recursively(const std::string& path);
}
