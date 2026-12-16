/*
 * Copyright © Weaselway contributors
 * SPDX-License-Identifier: MIT
 */

#ifndef INTEL_DXVA_UNLOCK_H
#define INTEL_DXVA_UNLOCK_H

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __linux__

/* Keeps every D3D12 allocation the process locks mapped until it is
 * destroyed, so Intel's WSL video driver finds its command buffer where it
 * left it. Call it after the D3D12 device exists and before creating a video
 * decoder, encoder or processor. Does nothing without that driver.
 */
void intel_dxva_unlock_fix(void);

#else

static inline void intel_dxva_unlock_fix(void) {}

#endif

#ifdef __cplusplus
}
#endif

#endif
