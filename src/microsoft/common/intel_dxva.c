/*
 * Copyright © Weaselway contributors
 * SPDX-License-Identifier: MIT
 */

#include "intel_dxva.h"
#include "wsl_got.h"

#include <dlfcn.h>
#include <link.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "util/log.h"
#include "util/simple_mtx.h"

/* Two bugs of Intel's video driver for WSL (libigd12dxva64.so), both worked
 * around by replacing a GOT slot.
 *
 * Recursive mutexes (seen with the HD 630 driver 31.0.101.2145): the driver
 * creates its mutexes with pthread_mutex_init(m, NULL) and then locks some
 * of them again on the same thread. That works with the Windows critical
 * sections the code was written for, but a default pthread mutex deadlocks:
 * the first DecodeFrame never returns. The driver calls pthread_mutex_init
 * through its GOT, so we replace that slot with a version that makes default
 * mutexes recursive. Mutexes it created while loading stay as they are; the
 * one that deadlocks belongs to the video decoder, which is created later.
 *
 * Unlocks (seen on Arc 140V and Arc B390): the driver unlocks its command
 * buffer after each submission, locks it again and keeps writing through the
 * old pointer. dxgkrnl unmaps an allocation when its lock count drops to 0
 * and maps it again on the next lock, wherever mmap finds room. If another
 * thread maps memory in between, the buffer moves and the decoder crashes on
 * the stale pointer. libd3d12core.so makes every unlock in the process
 * through libdxcore.so's D3DKMTUnlock2, so we replace that slot with a
 * function that does nothing. dxgkrnl then keeps each locked allocation
 * mapped at one address until the allocation is destroyed, and a later Lock2
 * returns that address without a call to the host (wsl-adr 0021).
 */
#define DRIVER_NAME "libigd12dxva64.so"
#define MAX_COPIES 4

static simple_mtx_t lock = SIMPLE_MTX_INITIALIZER;
static bool unlock_hooked;

static int
recursive_mutex_init(pthread_mutex_t *mutex, const pthread_mutexattr_t *attr)
{
   if (attr)
      return pthread_mutex_init(mutex, attr);

   pthread_mutexattr_t recursive;
   pthread_mutexattr_init(&recursive);
   pthread_mutexattr_settype(&recursive, PTHREAD_MUTEX_RECURSIVE);
   int ret = pthread_mutex_init(mutex, &recursive);
   pthread_mutexattr_destroy(&recursive);
   return ret;
}

static int
keep_locked(const void *args)
{
   return 0;
}

struct copies {
   char *paths[MAX_COPIES];
   unsigned count;
};

static int
find_driver(struct dl_phdr_info *info, size_t size, void *data)
{
   struct copies *copies = data;
   const char *base = strrchr(info->dlpi_name, '/');
   if (base && strcmp(base + 1, DRIVER_NAME) == 0 && copies->count < MAX_COPIES)
      copies->paths[copies->count++] = strdup(info->dlpi_name);
   return 0;
}

/* Hooks the slot of name in the already loaded library path. */
static void
hook(const char *path, const char *name, void *value)
{
   /* Only takes a reference: the library is already loaded. */
   void *handle = dlopen(path, RTLD_LAZY | RTLD_NOLOAD);
   if (!handle)
      return;

   struct link_map *lm;
   void **slot = NULL;
   if (dlinfo(handle, RTLD_DI_LINKMAP, &lm) == 0)
      slot = wsl_got_find_slot(lm, name);
   if (slot && *slot != value &&
       (!wsl_got_pin_self() || !wsl_got_store(lm, slot, value)))
      mesa_logw("intel_dxva: cannot hook %s in %s, video may hang or crash", name, path);
   dlclose(handle);
}

void
intel_dxva_fix(void)
{
   simple_mtx_lock(&lock);
   /* dlopen must not run inside dl_iterate_phdr, it holds the loader lock. */
   struct copies copies = {0};
   dl_iterate_phdr(find_driver, &copies);
   for (unsigned i = 0; i < copies.count; i++) {
      hook(copies.paths[i], "pthread_mutex_init", (void *)recursive_mutex_init);
      free(copies.paths[i]);
   }
   /* The driver may load after the first call, so retry until it is there. */
   if (copies.count && !unlock_hooked) {
      hook("libd3d12core.so", "D3DKMTUnlock2", (void *)keep_locked);
      unlock_hooked = true;
   }
   simple_mtx_unlock(&lock);
}
