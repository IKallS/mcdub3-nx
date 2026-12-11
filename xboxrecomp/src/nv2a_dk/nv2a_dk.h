/* nv2a_dk.h -- deko3d renderer for the NV2A pushbuffer executor (Switch).
 * Call nv2a_dk_install() before the title starts rendering, with the
 * executor enabled (RECOMP_PB_EXEC). docs/decisions/0011. */
#ifndef NV2A_DK_H
#define NV2A_DK_H

#include <stdint.h>

void nv2a_dk_install(void);

#endif
