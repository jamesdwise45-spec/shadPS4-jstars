// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// tex_replace.h -- HD texture dump and replacement, hooked into the texture cache and texture binding.
// Presentation only: never touches guest memory, guest timing or what the game reads back.
//
//   JSTARS_TEX_DUMP=<dir>        write every distinct texture the game uploads, once, as <key>.dds + <key>.json
//   JSTARS_TEX_PACK=<dir>        sample <key>.dds from <dir> instead of the game's texture when one exists
//   JSTARS_TEX_BUDGET_MB=<n>     VRAM allowed for resident replacements (default 300)
//   JSTARS_TEX_DUMP_MIN=<n>      smallest width/height dumped (default 8)
//
// With neither DUMP nor PACK set, TexHooksActive() is false and the texture cache runs its stock path.
#pragma once

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace VideoCore {
struct Image;
struct ImageViewInfo;
} // namespace VideoCore

namespace Vulkan {
class Runtime;
class Scheduler;
} // namespace Vulkan

namespace JStars::Gfx {

extern const bool g_tex_hooks;

inline bool TexHooksActive() {
    return g_tex_hooks;
}

// Texture cache, before recording a guest upload. Returns true if the upload should be keyed (the data came from the
// CPU side of guest memory and the image is plain texture art); otherwise clears the image's key.
bool BeginUpload(VideoCore::Image& image);

// Texture cache, right after the upload was recorded. `data_hash` is the XXH3-64 of the guest bytes.
void EndUpload(VideoCore::Image& image, u64 data_hash, Vulkan::Runtime& runtime, Vulkan::Scheduler& scheduler);

// Texture binding: the view to sample instead of the game's own, or a null handle. A non-null view is in
// eShaderReadOnlyOptimal layout. Never blocks: a replacement that is not resident yet is requested and the game's
// texture is used meanwhile.
vk::ImageView FindReplacement(const VideoCore::Image& image, const VideoCore::ImageViewInfo& view,
                              Vulkan::Runtime& runtime, Vulkan::Scheduler& scheduler);

} // namespace JStars::Gfx
