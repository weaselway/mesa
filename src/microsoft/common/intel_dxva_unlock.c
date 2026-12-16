/*
 * Copyright © Weaselway contributors
 * SPDX-License-Identifier: MIT
 */

#include "intel_dxva_unlock.h"
#include "wsl_got.h"

#include <dlfcn.h>
#include <link.h>
#include <string.h>

#include "util/log.h"
#include "util/u_call_once.h"

/* Intel's video driver for WSL (libigd12dxva64.so, seen on Arc 140V and Arc
 * B390) unlocks its command buffer after each submission, locks it again and
 * keeps writing through the old pointer. dxgkrnl unmaps an allocation when
 * its lock count drops to 0 and maps it again on the next lock, wherever
 * mmap finds room. If another thread maps memory in between, the buffer
 * moves and the decoder crashes on the stale pointer.
 *
 * libd3d12core.so makes every unlock in the process through libdxcore.so's
 * D3DKMTUnlock2, so we replace that GOT slot with a function that does
 * nothing. dxgkrnl then keeps each locked allocation mapped at one address
 * until the allocation is destroyed, and a later Lock2 returns that address
 * without a call to the host.
 */
static int
keep_locked(const void *args)
{
   return 0;
}

static int
find_driver(struct dl_phdr_info *info, size_t size, void *data)
{
   const char *base = strrchr(info->dlpi_name, '/');
   return base && strcmp(base + 1, "libigd12dxva64.so") == 0;
}

static void
install(void)
{
   /* dlopen must not run inside dl_iterate_phdr, it holds the loader lock. */
   if (!dl_iterate_phdr(find_driver, NULL))
      return;

   void *core = dlopen("libd3d12core.so", RTLD_LAZY | RTLD_NOLOAD);
   if (!core)
      return;

   struct link_map *lm;
   void **slot = NULL;
   if (dlinfo(core, RTLD_DI_LINKMAP, &lm) == 0)
      slot = wsl_got_find_slot(lm, "D3DKMTUnlock2");
   if (!slot || !wsl_got_pin_self() || !wsl_got_store(lm, slot, (void *)keep_locked))
      mesa_logw("intel_dxva_unlock: cannot hook D3DKMTUnlock2, video decode may crash");
   dlclose(core);
}

void
intel_dxva_unlock_fix(void)
{
   static util_once_flag once = UTIL_ONCE_FLAG_INIT;
   util_call_once(&once, install);
}
