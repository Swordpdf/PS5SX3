#!/usr/bin/env python3
"""PS5SX3 (TB7): the patches to RADV-PS5 (Mihawk's Mesa fork at 47e9eb61ee7e), as exact replacements in the fork's files.

    python3 -I patch_mesa.py <dir with the fork's original files> <out dir>

Reads src/util/mesa_cache_db.c, src/amd/vulkan/winsys/ps5/radv_ps5_bo.c and src/amd/vulkan/winsys/ps5/radv_ps5_winsys.h under the first
directory and writes the patched copies under the second (same relative paths). Stops if an anchor is not found exactly once.

  0001 (mesa_cache_db.c): a read of an owned shader cache database never writes the index file and never waits more than 20 ms for the
       database's lock (TB5 and TB6: hangs of 8 s and more with the RSX thread in the cache's file writes).
  0002 (radv_ps5_bo.c, radv_ps5_winsys.h): the winsys counts its buffers' direct memory by kind as well (RADV's priority and the 32-bit
       window), for the title's [MEM] lines: what holds the gigabytes the driver keeps in some games (TB6: God of War: Ascension 2.3 to
       3.4 GB beside RPCS3's own Vulkan memory).
"""
import os
import sys

src_root, out_root = sys.argv[1], sys.argv[2]
FILES = ["src/util/mesa_cache_db.c", "src/amd/vulkan/winsys/ps5/radv_ps5_bo.c", "src/amd/vulkan/winsys/ps5/radv_ps5_winsys.h"]
text = {f: open(os.path.join(src_root, f), encoding="utf-8").read() for f in FILES}


def rep(f, old, new):
    n = text[f].count(old)
    if n != 1:
        sys.exit("%s: anchor found %d times: %r" % (f, n, old[:80]))
    text[f] = text[f].replace(old, new)


# ---------------------------------------------------------------------------------------------------------------------------- 0001
F = "src/util/mesa_cache_db.c"
rep(F, """static uint64_t to_mesa_cache_db_hash(const uint8_t *cache_key_160bit)""",
    """/* PS5SX3 (TB7): a reader of an owned database (the RSX thread, a compile thread) waits at most 20 ms for the lock, which a write of a
 * new entry, a compaction or the close holds while it does file I/O; after that the entry counts as missing and the caller compiles
 * the shader. On the PS5 such a write, when the file system did not finish it, held the RSX thread here for 8 s and more (PS5SX3 TB5
 * and TB6 hang reports). simple_mtx has no trylock: this is its fast path (the futex word from 0 to 1) or the mutex's own. */
static bool
mesa_db_trylock_mtx(simple_mtx_t *mtx)
{
#if UTIL_FUTEX_SUPPORTED
   return p_atomic_cmpxchg(&mtx->val, 0, 1) == 0;
#else
   _simple_mtx_init_with_once(mtx);
   return mtx_trylock(&mtx->mtx) == thrd_success;
#endif
}

static bool
mesa_db_lock_for_read(struct mesa_cache_db *db)
{
   if (!db->owned)
      return mesa_db_lock(db);

   const int64_t give_up = os_time_get_nano() + 20 * 1000 * 1000;

   while (!mesa_db_trylock_mtx(&db->flock_mtx)) {
      if (os_time_get_nano() >= give_up)
         return false;
      os_time_sleep(50);
   }

   return true;
}

static uint64_t to_mesa_cache_db_hash(const uint8_t *cache_key_160bit)""")

rep(F, """   void *data = NULL;

   if (!mesa_db_lock(db))
      return NULL;

   if (!db->alive)
      goto fail;

   if (!mesa_db_refresh(db))
      goto fail_fatal;

   hash_entry = _mesa_hash_table_u64_search(db->index_db, hash);""",
    """   void *data = NULL;

   if (!mesa_db_lock_for_read(db))
      return NULL;

   if (!db->alive)
      goto fail;

   if (!mesa_db_refresh(db))
      goto fail_fatal;

   hash_entry = _mesa_hash_table_u64_search(db->index_db, hash);""")

rep(F, """      if (db->dirty_times >= 256 && !mesa_db_write_times(db))
         goto fail_fatal;
""",
    """      /* PS5SX3 (TB7): no longer written from here every 256 hits (256 seeks, reads and writes of the index file under the lock, on
       * the thread that reads: the RSX thread at times): the times reach the index file before a compaction (mesa_db_compact
       * writes them first, as it sorts by them) and when the database closes. */
""")

# ---------------------------------------------------------------------------------------------------------------------------- 0002
H = "src/amd/vulkan/winsys/ps5/radv_ps5_winsys.h"
rep(H, """   /* Host memory the application owns (buffer_from_ptr), which the buffer
    * does not free. */
   bool imported;
};""",
    """   /* Host memory the application owns (buffer_from_ptr), which the buffer
    * does not free. */
   bool imported;
   /* PS5SX3 (TB7): its kind for radv_ps5_allocated_by_kind (radv_ps5_bo_kind). */
   uint8_t kind;
};""")

rep(H, """/* Direct memory held by every winsys in the process. */
extern uint64_t radv_ps5_allocated_bytes;""",
    """/* Direct memory held by every winsys in the process. */
extern uint64_t radv_ps5_allocated_bytes;

/* PS5SX3 (TB7): the same by kind, and the buffers of each kind: 0 the application's memory (RADV's priorities up to
 * RADV_BO_PRIORITY_APPLICATION_MAX), 1 query pools, 2 priority 30 in the 32-bit window (descriptor pools), 3 priority 30 elsewhere
 * (upload buffers, fences), 4 priority 31 in the 32-bit window (shader arenas), 5 priority 31 elsewhere (scratch, command streams),
 * 6 anything else. Read by the title's [MEM] lines (weak symbols there). */
#define RADV_PS5_BO_KINDS 7
extern uint64_t radv_ps5_allocated_by_kind[RADV_PS5_BO_KINDS];
extern uint64_t radv_ps5_buffers_by_kind[RADV_PS5_BO_KINDS];""")

B = "src/amd/vulkan/winsys/ps5/radv_ps5_bo.c"
rep(B, """uint64_t radv_ps5_allocated_bytes;
""",
    """uint64_t radv_ps5_allocated_bytes;
uint64_t radv_ps5_allocated_by_kind[RADV_PS5_BO_KINDS];
uint64_t radv_ps5_buffers_by_kind[RADV_PS5_BO_KINDS];

/* PS5SX3 (TB7): see radv_ps5_allocated_by_kind in radv_ps5_winsys.h. */
static uint8_t
radv_ps5_bo_kind(unsigned priority, enum radeon_bo_flag flags)
{
   const bool window32 = flags & RADEON_FLAG_32BIT;
   if (priority <= RADV_BO_PRIORITY_APPLICATION_MAX)
      return 0;
   if (priority == RADV_BO_PRIORITY_QUERY_POOL)
      return 1;
   if (priority == RADV_BO_PRIORITY_DESCRIPTOR)
      return window32 ? 2 : 3;
   if (priority == RADV_BO_PRIORITY_SHADER)
      return window32 ? 4 : 5;
   return 6;
}
""")

rep(B, """                       enum radeon_bo_flag flags, unsigned priority, uint64_t replay_address,
                       struct radeon_winsys_bo **out_bo)
{
   (void)priority;
""", """                       enum radeon_bo_flag flags, unsigned priority, uint64_t replay_address,
                       struct radeon_winsys_bo **out_bo)
{
""")

rep(B, """   p_atomic_add(&radv_ps5_allocated_bytes, bo->memory.bytes);
   if (domain & RADEON_DOMAIN_VRAM)""",
    """   p_atomic_add(&radv_ps5_allocated_bytes, bo->memory.bytes);
   bo->kind = radv_ps5_bo_kind(priority, flags);
   p_atomic_add(&radv_ps5_allocated_by_kind[bo->kind], bo->memory.bytes);
   p_atomic_inc(&radv_ps5_buffers_by_kind[bo->kind]);
   if (domain & RADEON_DOMAIN_VRAM)""")

rep(B, """   p_atomic_add(&radv_ps5_allocated_bytes, -(int64_t)bo->memory.bytes);
   if (bo->base.initial_domain & RADEON_DOMAIN_VRAM)""",
    """   p_atomic_add(&radv_ps5_allocated_bytes, -(int64_t)bo->memory.bytes);
   p_atomic_add(&radv_ps5_allocated_by_kind[bo->kind], -(int64_t)bo->memory.bytes);
   p_atomic_dec(&radv_ps5_buffers_by_kind[bo->kind]);
   if (bo->base.initial_domain & RADEON_DOMAIN_VRAM)""")

for f in FILES:
    out = os.path.join(out_root, f)
    os.makedirs(os.path.dirname(out), exist_ok=True)
    open(out, "w", encoding="utf-8").write(text[f])
    print("patched:", f)
