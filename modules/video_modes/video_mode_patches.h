#ifndef VIDEO_MODE_PATCHES_H
#define VIDEO_MODE_PATCHES_H

#include "pilot_mod_util.h"

void vmod_patch_begin(const PilotApi *api);
size_t vmod_patch_checkpoint(void);
int vmod_patch_rollback(size_t checkpoint);
void vmod_patch_end(void);

int vmod_patch_ap(uint64_t address, const uint8_t *after, size_t len, int protection);
int vmod_patch_avcam(int fd, uint64_t address, const uint8_t *after, size_t len);
int vmod_patch_avcam_mapped(uint8_t *dst, uint64_t address, const uint8_t *after, size_t len);
PilotStatus vmod_patch_cp(uint64_t address, const uint8_t *expected, const uint8_t *after,
                          size_t len, int code, uint32_t *applied, uint32_t *skipped);

#endif
