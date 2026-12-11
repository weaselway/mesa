/*
 * Copyright © Weaselway contributors
 * SPDX-License-Identifier: MIT
 */

#include "wsl_sandbox.h"
#include "wsl_got.h"

#include <dlfcn.h>
#include <errno.h>
#include <libgen.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "util/log.h"
#include "util/u_call_once.h"

/* In a Flatpak sandbox /usr belongs to the runtime and /dev only has the
 * devices the app may use. weaselway's GL extension mounts WSL's libraries
 * and driver store at wsl/lib and wsl/drivers next to our lib/ directory,
 * and the dri device permission brings /dev/dri/dxg, a copy of the /dev/dxg
 * node. libdxcore.so opens /dev/dxg while it loads, too early for a hook,
 * but the sandbox's /dev is a tmpfs the app owns, so we add a link to the
 * copy there. libd3d12core.so loads the vendor driver from the /usr/lib/wsl/drivers path
 * the host reports, and the vendor's libraries load each other by such paths
 * too, so we rewrite them through the GOT slot for dlopen of each WSL library
 * loaded through the hook.
 */
#define WSL_PREFIX "/usr/lib/wsl/"
#define DXG "/dev/dxg"
#define SANDBOX_DXG "/dev/dri/dxg"

static char root[PATH_MAX];

static void *hook_dlopen(const char *path, int flags);

/* Points the library's dlopen calls at hook_dlopen, if it is one of WSL's. */
static bool
patch(void *handle)
{
   struct link_map *lm;
   if (!handle || dlinfo(handle, RTLD_DI_LINKMAP, &lm) != 0)
      return false;
   if (strncmp(lm->l_name, root, strlen(root)) != 0)
      return true;

   void **slot = wsl_got_find_slot(lm, "dlopen");
   if (!slot)
      return true;
   return wsl_got_pin_self() && wsl_got_store(lm, slot, (void *)hook_dlopen);
}

static void *
hook_dlopen(const char *path, int flags)
{
   char redirected[PATH_MAX];
   Dl_info caller;
   if (path && strncmp(path, WSL_PREFIX, strlen(WSL_PREFIX)) == 0 &&
       snprintf(redirected, sizeof(redirected), "%s/%s", root,
                path + strlen(WSL_PREFIX)) < (int)sizeof(redirected)) {
      path = redirected;
   } else if (path && !strchr(path, '/') &&
              dladdr(__builtin_return_address(0), &caller) && caller.dli_fname &&
              strrchr(caller.dli_fname, '/')) {
      /* The loader sees us as the caller, so it no longer searches the
       * caller's RUNPATH, $ORIGIN for WSL's libraries. Search it here.
       */
      int dir = strrchr(caller.dli_fname, '/') - caller.dli_fname;
      if (snprintf(redirected, sizeof(redirected), "%.*s/%s", dir, caller.dli_fname,
                   path) < (int)sizeof(redirected) &&
          access(redirected, F_OK) == 0)
         path = redirected;
   }

   void *handle = dlopen(path, flags);
   /* Not fatal: only that library's own loads stay unredirected. */
   if (handle && !patch(handle))
      mesa_logw("wsl: cannot redirect the loads of %s", path);
   return handle;
}

static void
install(void)
{
   Dl_info info;
   char lib[PATH_MAX];
   if (!dladdr((void *)wsl_sandbox_init, &info) || !info.dli_fname ||
       snprintf(lib, sizeof(lib), "%s", info.dli_fname) >= (int)sizeof(lib))
      return;

   /* .../GL/host/lib/libgallium.so -> .../GL/host/wsl. Only the extension
    * has one, so this is how we know we are in a sandbox: /dev/dxg can
    * already be there, linked by an earlier process in the same sandbox.
    */
   snprintf(root, sizeof(root), "%s/wsl", dirname(dirname(lib)));
   if (access(root, F_OK) != 0)
      return;

   /* WSL's libraries are not on the sandbox's library path, so we load them
    * by path, and later loads by name find these copies. libd3d12core.so
    * brings libdxcore.so, which opens /dev/dxg as it loads.
    */
   char core[PATH_MAX], d3d12[PATH_MAX];
   snprintf(core, sizeof(core), "%s/lib/libd3d12core.so", root);
   snprintf(d3d12, sizeof(d3d12), "%s/lib/libd3d12.so", root);
   if ((access(DXG, F_OK) != 0 && access(SANDBOX_DXG, F_OK) == 0 &&
        symlink("dri/dxg", DXG) != 0 && errno != EEXIST) ||
       /* Never closed: the hook must stay as long as the library is loaded. */
       !patch(dlopen(core, RTLD_LAZY | RTLD_LOCAL)) || !dlopen(d3d12, RTLD_LAZY | RTLD_LOCAL))
      mesa_logw("wsl: cannot redirect WSL's paths into the sandbox, D3D12 will fail");
}

void
wsl_sandbox_init(void)
{
   static util_once_flag once = UTIL_ONCE_FLAG_INIT;
   util_call_once(&once, install);
}
