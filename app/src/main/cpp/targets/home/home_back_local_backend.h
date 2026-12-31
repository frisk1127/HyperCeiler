/* SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { HC_BACK_ICON_SIZE = 96, HC_BACK_ICON_BYTES = 96 * 96 * 4 };

// Optional: register libapp_launcher.so's hyper_foundation::resources_util::get_resources symbol
// so Tier-3 APK/split-APK drawable icon loading works in addition to MIUI mod icons & TaskDescription.
void hc_back_local_set_get_resources(void *fn);

// Resolve hyper_foundation::resources_util::get_resources from libapp_launcher.so ELF bytes
// (scanning .symtab/.dynsym and .gnu_debugdata via /system/lib64/liblzma.so).
void hc_back_local_resolve_get_resources(const void *elf_bytes, size_t elf_len, uintptr_t load_base);

// Query the previous standard task (skipping PiP and Freeform) and populate a 96x96 squircle RGBA icon.
// Returns true if a valid previous task exists (task_id > 0); *out_has_icon indicates whether out_rgba96 was filled.
bool hc_back_local_preload(int32_t *out_task_id, uint8_t *out_rgba96, bool *out_has_icon);

// Trigger HyperOS native extended linear-motor haptic feedback directly inside the launcher process.
// Returns true if the native haptic call was dispatched.
bool hc_back_local_haptic(void *runtime_arc);

// Switch directly to the previous standard app inside the launcher process via Scene_start_activity_from_recents.
// If expected_task_id > 0, prefers that task if still valid; otherwise re-queries the previous standard task.
bool hc_back_local_switch(int32_t expected_task_id);

#ifdef __cplusplus
}
#endif
