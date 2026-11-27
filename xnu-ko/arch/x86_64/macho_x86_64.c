// SPDX-License-Identifier: APSL-2.0
/* x86_64 Mach-O relocation/rebase support (no PAC on x86_64). */
#include "../../xrt.h"
#include "../../macho.h"

int macho_rebase(struct xnu_image *img)
{
	(void)img;
	return 0;
}
