/*
 * Copyright © Weaselway contributors
 * SPDX-License-Identifier: MIT
 */

#ifndef INTEL_DXVA_H
#define INTEL_DXVA_H

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __linux__

/* Works around two bugs of Intel's WSL video driver, see intel_dxva.c. Call
 * it after the D3D12 device exists and before creating a video decoder,
 * encoder or processor. Does nothing without that driver.
 */
void intel_dxva_fix(void);

#else

static inline void intel_dxva_fix(void) {}

#endif

#ifdef __cplusplus
}
#endif

#endif
