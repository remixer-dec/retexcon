#pragma once

#include <cstddef>
#include <cstdint>

#define TEXTURE_LAB_REENCODER_ABI 2
#define TEXTURE_LAB_REENCODER_USE_BUILTIN 1

#if defined(__GNUC__) || defined(__clang__)
#define TEXTURE_LAB_REENCODER_EXPORT __attribute__((visibility("default")))
#else
#define TEXTURE_LAB_REENCODER_EXPORT
#endif

extern "C" {
TEXTURE_LAB_REENCODER_EXPORT const char *texture_lab_reencoder_name();
// ABI 2: `target` is a packed reencode request (format/mode/threads/backend),
// not a fixed target index. Plugins must export this so a stale ABI 1 plugin is
// rejected instead of silently misreading the request.
TEXTURE_LAB_REENCODER_EXPORT uint32_t texture_lab_reencoder_abi();
TEXTURE_LAB_REENCODER_EXPORT int texture_lab_reencoder_convert(const char *dds_path,
                                                               uint32_t target, uint32_t quality,
                                                               uint8_t **result,
                                                               size_t *result_size);
TEXTURE_LAB_REENCODER_EXPORT void texture_lab_reencoder_free(void *result);
}
