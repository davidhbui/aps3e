#pragma once

// Texture dumping & replacement support (HD texture pack workflow).
//
// Dump:     when enabled, every shader-read texture the game uploads is decoded
//           to RGBA8 and written once as <config>/texture_dump/<title>/<hash>.png
// Replace:  when enabled, before a texture is uploaded we look for
//           <config>/texture_replace/<title>/<hash>.png and, if present, upload
//           that image (as A8R8G8B8) in place of the game's texture.
//
// The <hash> is a stable 64-bit content hash of the source texture (mip-0 bytes
// plus key metadata), so dumped and replacement files line up automatically.

#include <util/types.hpp>
#include <vector>
#include "Emu/RSX/Common/TextureUtils.h"

namespace rsx::texture_replace
{
	// Stable content hash of a guest texture (mip-0 source bytes + gcm format + dims).
	u64 hash_texture(u32 gcm_format, u16 width, u16 height, u16 mipmaps,
		const std::vector<rsx::subresource_layout>& layout);

	// Like hash_texture, but memoised per guest address. A cheap fingerprint (metadata
	// + head/tail sample of the source) detects content changes; if the bytes are
	// unchanged since the last upload at this address, the previously computed full
	// hash is reused instead of re-scanning the whole image. This removes the dominant
	// per-frame cost when a texture is re-uploaded every frame.
	u64 hash_texture_cached(u32 rsx_addr, u32 gcm_format, u16 width, u16 height, u16 mipmaps,
		const std::vector<rsx::subresource_layout>& layout);

	// If dumping is enabled and this hash hasn't been dumped yet, decode mip-0 to
	// RGBA8 and write it to the dump folder. No-op for unsupported formats.
	void dump_texture(u64 hash, u32 gcm_format, u16 width, u16 height, bool swizzled,
		const std::vector<rsx::subresource_layout>& layout);

	// A decoded replacement image with a full mip chain. Each entry of `mips` is one
	// mip level as A8R8G8B8 guest-order bytes ([A,R,G,B] per texel); mips[0] is the
	// base level (width x height), mips[i] is (width>>i) x (height>>i). Owned by the
	// internal cache (valid for the process lifetime).
	struct replacement
	{
		u16 width = 0;
		u16 height = 0;
		const std::vector<std::vector<u8>>* mips = nullptr;
	};

	// Cheap (O(1), no disk I/O) pre-check: is there any replacement PNG whose
	// dimensions are exactly width x height? Because replacements are 1:1, a texture
	// with no dimension match can never be replaced, so callers can skip the
	// (O(texture size)) content hash entirely. The replacement folder is scanned
	// once and cached; reset() forces a rescan.
	bool has_replacement_for_dims(u16 width, u16 height);

	// Look up a replacement PNG for this hash. Decodes + builds `mip_count` mip levels
	// and caches on first hit. Returns true and fills `out` if a replacement exists.
	bool get_replacement(u64 hash, u16 mip_count, replacement& out);

	// Reset per-title state (cached title id, dumped set, replacement cache).
	void reset();
}
