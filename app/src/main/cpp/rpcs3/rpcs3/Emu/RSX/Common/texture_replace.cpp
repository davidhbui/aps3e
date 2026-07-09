#include "stdafx.h"
#include "texture_replace.h"

#include "Emu/System.h"
#include "Utilities/File.h"
#include "../rsx_utils.h"
#include "../gcm_enums.h"
#include "3rdparty/bcdec/bcdec.hpp"

#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <string>
#include <algorithm>

// stb_image (decode) implementation lives in stb_image.cpp; we only need the
// declarations here. stb_image_write has no implementation TU anywhere, so we
// provide it here exactly once. Silence the header's warnings like stb_image.cpp.
#ifdef _MSC_VER
#pragma warning(push, 0)
#include <stb_image.h>
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>
#pragma warning(pop)
#else
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wcast-qual"
#pragma GCC diagnostic ignored "-Wsign-compare"
#include <stb_image.h>
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>
#pragma GCC diagnostic pop
#endif

LOG_CHANNEL(tex_repl_log, "TEX");

namespace rsx::texture_replace
{
	namespace
	{
		std::mutex g_mutex;
		std::string g_title;                                     // cached title id
		std::unordered_set<u64> g_dumped;                        // hashes written this session
		std::unordered_map<u64, std::vector<std::vector<u8>>> g_replacements; // hash -> A8R8G8B8 mip chain
		std::unordered_map<u64, std::pair<u16, u16>> g_replacement_dims;

		// Directory pre-scan (done once, cached until reset()). Lets the hot path
		// answer "does a replacement exist?" from memory instead of hitting the disk
		// (fs::exists) for every uploaded texture.
		bool g_scanned = false;
		std::unordered_set<u64> g_avail_hashes;                  // hashes present as replacement PNGs
		std::unordered_set<u32> g_avail_dims;                    // (width<<16)|height present among replacements

		// Per-address memo of the expensive full-content hash. Keyed by guest address;
		// value is {cheap fingerprint, full hash}. If the fingerprint still matches, the
		// bytes are unchanged and the full hash can be reused without re-scanning.
		std::unordered_map<u32, std::pair<u64, u64>> g_hash_cache;

		inline u32 pack_dims(u16 w, u16 h) { return (static_cast<u32>(w) << 16) | h; }

		// Box-filter (2x2 average) downscale of an A8R8G8B8 image to half size (min 1).
		// Averaging is per-channel, so it works regardless of channel order.
		std::vector<u8> downscale_half(const std::vector<u8>& src, u32 sw, u32 sh)
		{
			const u32 dw = std::max(1u, sw / 2);
			const u32 dh = std::max(1u, sh / 2);
			std::vector<u8> dst(usz(dw) * dh * 4);
			for (u32 y = 0; y < dh; y++)
			{
				const u32 sy0 = std::min(y * 2, sh - 1);
				const u32 sy1 = std::min(sy0 + 1, sh - 1);
				for (u32 x = 0; x < dw; x++)
				{
					const u32 sx0 = std::min(x * 2, sw - 1);
					const u32 sx1 = std::min(sx0 + 1, sw - 1);
					for (u32 c = 0; c < 4; c++)
					{
						const u32 a = src[(usz(sy0) * sw + sx0) * 4 + c];
						const u32 b = src[(usz(sy0) * sw + sx1) * 4 + c];
						const u32 e = src[(usz(sy1) * sw + sx0) * 4 + c];
						const u32 f = src[(usz(sy1) * sw + sx1) * 4 + c];
						dst[(usz(y) * dw + x) * 4 + c] = static_cast<u8>((a + b + e + f + 2) / 4);
					}
				}
			}
			return dst;
		}

		const std::string& title_id()
		{
			if (g_title.empty())
			{
				g_title = Emu.GetTitleID();
				if (g_title.empty())
				{
					g_title = "unknown";
				}
			}
			return g_title;
		}

		std::string config_root()
		{
			std::string dir = fs::get_config_dir();
			if (!dir.empty() && dir.back() != '/' && dir.back() != '\\')
			{
				dir += '/';
			}
			return dir;
		}

		std::string dump_dir()    { return config_root() + "texture_dump/" + title_id() + "/"; }
		std::string replace_dir() { return config_root() + "texture_replace/" + title_id() + "/"; }

		std::string hash_name(u64 hash) { return fmt::format("%016x", hash); }

		// Parse a "<16 lowercase/upper hex>.png" file name into its hash. Returns false
		// for anything that isn't exactly one of our replacement file names.
		bool parse_hash_name(const std::string& name, u64& out)
		{
			if (name.size() != 20 || name.compare(16, 4, ".png") != 0)
			{
				return false;
			}
			u64 v = 0;
			for (int i = 0; i < 16; i++)
			{
				const char c = name[i];
				u32 d;
				if (c >= '0' && c <= '9')      d = c - '0';
				else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
				else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
				else return false;
				v = (v << 4) | d;
			}
			out = v;
			return true;
		}

		// Scan the replacement folder once, recording which hashes exist and which
		// dimensions occur (PNG header read only). Caller must hold g_mutex.
		void ensure_scanned()
		{
			if (g_scanned)
			{
				return;
			}
			g_scanned = true;
			g_avail_hashes.clear();
			g_avail_dims.clear();

			const std::string dir = replace_dir();
			if (!fs::is_dir(dir))
			{
				return;
			}

			for (const auto& entry : fs::dir(dir))
			{
				if (entry.is_directory)
				{
					continue;
				}
				u64 hv = 0;
				if (!parse_hash_name(entry.name, hv))
				{
					continue;
				}
				g_avail_hashes.insert(hv);

				int w = 0, h = 0, comp = 0;
				if (stbi_info((dir + entry.name).c_str(), &w, &h, &comp) && w > 0 && h > 0)
				{
					g_avail_dims.insert(pack_dims(static_cast<u16>(w), static_cast<u16>(h)));
				}
			}

			tex_repl_log.notice("Scanned %u replacement textures (%u distinct sizes) in %s",
				static_cast<u32>(g_avail_hashes.size()), static_cast<u32>(g_avail_dims.size()), dir);
		}

		// ---- pixel expansion helpers ------------------------------------------------
		inline u8 expand5(u32 v) { return static_cast<u8>((v << 3) | (v >> 2)); }
		inline u8 expand6(u32 v) { return static_cast<u8>((v << 2) | (v >> 4)); }
		inline u8 expand4(u32 v) { return static_cast<u8>(v * 17); }
		inline u8 expand1(u32 v) { return v ? 255 : 0; }

		// Decode mip-0 of a guest texture to a tightly-packed RGBA8 buffer.
		// Returns false for formats we don't (yet) handle.
		bool decode_to_rgba(u32 gcm_format, u16 width, u16 height, bool swizzled,
			const rsx::subresource_layout& sl, std::vector<u8>& out)
		{
			const u8* const src = sl.data.data<u8>();
			if (!src || width == 0 || height == 0)
			{
				return false;
			}

			out.assign(usz(width) * height * 4, 0);
			auto store = [&](u32 x, u32 y, u8 r, u8 g, u8 b, u8 a)
			{
				u8* p = out.data() + (usz(y) * width + x) * 4;
				p[0] = r; p[1] = g; p[2] = b; p[3] = a;
			};

			switch (gcm_format)
			{
			// ---- 32bpp ------------------------------------------------------------
			case CELL_GCM_TEXTURE_A8R8G8B8:
			case CELL_GCM_TEXTURE_D8R8G8B8:
			{
				const bool opaque = (gcm_format == CELL_GCM_TEXTURE_D8R8G8B8);
				std::vector<u32> linear;
				const u8* base = src;
				u32 pitch_bytes = sl.pitch_in_block * 4;
				if (swizzled)
				{
					linear.resize(usz(width) * height);
					rsx::convert_linear_swizzle<u32, true>(src, linear.data(), width, height, u32(width) * 4);
					base = reinterpret_cast<const u8*>(linear.data());
					pitch_bytes = u32(width) * 4;
				}
				for (u32 y = 0; y < height; y++)
				{
					const u8* row = base + usz(y) * pitch_bytes;
					for (u32 x = 0; x < width; x++)
					{
						const u8* t = row + x * 4; // big-endian ARGB => [A,R,G,B]
						store(x, y, t[1], t[2], t[3], opaque ? 255 : t[0]);
					}
				}
				return true;
			}
			// ---- 16bpp ------------------------------------------------------------
			case CELL_GCM_TEXTURE_R5G6B5:
			case CELL_GCM_TEXTURE_A1R5G5B5:
			case CELL_GCM_TEXTURE_D1R5G5B5:
			case CELL_GCM_TEXTURE_A4R4G4B4:
			case CELL_GCM_TEXTURE_R5G5B5A1:
			case CELL_GCM_TEXTURE_G8B8:
			{
				std::vector<u16> linear;
				const u8* base = src;
				u32 pitch_bytes = sl.pitch_in_block * 2;
				if (swizzled)
				{
					linear.resize(usz(width) * height);
					rsx::convert_linear_swizzle<u16, true>(src, linear.data(), width, height, u32(width) * 2);
					base = reinterpret_cast<const u8*>(linear.data());
					pitch_bytes = u32(width) * 2;
				}
				for (u32 y = 0; y < height; y++)
				{
					const u8* row = base + usz(y) * pitch_bytes;
					for (u32 x = 0; x < width; x++)
					{
						const u8* t = row + x * 2;
						const u32 v = (u32(t[0]) << 8) | t[1]; // big-endian u16
						switch (gcm_format)
						{
						case CELL_GCM_TEXTURE_R5G6B5:
							store(x, y, expand5(v >> 11), expand6((v >> 5) & 0x3f), expand5(v & 0x1f), 255);
							break;
						case CELL_GCM_TEXTURE_A1R5G5B5:
							store(x, y, expand5((v >> 10) & 0x1f), expand5((v >> 5) & 0x1f), expand5(v & 0x1f), expand1(v >> 15));
							break;
						case CELL_GCM_TEXTURE_D1R5G5B5:
							store(x, y, expand5((v >> 10) & 0x1f), expand5((v >> 5) & 0x1f), expand5(v & 0x1f), 255);
							break;
						case CELL_GCM_TEXTURE_A4R4G4B4:
							store(x, y, expand4((v >> 8) & 0xf), expand4((v >> 4) & 0xf), expand4(v & 0xf), expand4(v >> 12));
							break;
						case CELL_GCM_TEXTURE_R5G5B5A1:
							store(x, y, expand5((v >> 11) & 0x1f), expand5((v >> 6) & 0x1f), expand5((v >> 1) & 0x1f), expand1(v & 1));
							break;
						case CELL_GCM_TEXTURE_G8B8:
							store(x, y, t[0], t[1], 0, 255);
							break;
						default: break;
						}
					}
				}
				return true;
			}
			// ---- 8bpp -------------------------------------------------------------
			case CELL_GCM_TEXTURE_B8:
			{
				std::vector<u8> linear;
				const u8* base = src;
				u32 pitch_bytes = sl.pitch_in_block;
				if (swizzled)
				{
					linear.resize(usz(width) * height);
					rsx::convert_linear_swizzle<u8, true>(src, linear.data(), width, height, width);
					base = linear.data();
					pitch_bytes = width;
				}
				for (u32 y = 0; y < height; y++)
				{
					const u8* row = base + usz(y) * pitch_bytes;
					for (u32 x = 0; x < width; x++)
					{
						const u8 l = row[x];
						store(x, y, l, l, l, 255); // luminance
					}
				}
				return true;
			}
			// ---- compressed (DXT / BCn) ------------------------------------------
			case CELL_GCM_TEXTURE_COMPRESSED_DXT1:
			case CELL_GCM_TEXTURE_COMPRESSED_DXT23:
			case CELL_GCM_TEXTURE_COMPRESSED_DXT45:
			{
				const u32 block_bytes = (gcm_format == CELL_GCM_TEXTURE_COMPRESSED_DXT1) ? 8u : 16u;
				const u32 blocks_w = (width + 3) / 4;
				const u32 blocks_h = (height + 3) / 4;
				const u32 src_pitch = sl.pitch_in_block ? sl.pitch_in_block * block_bytes : blocks_w * block_bytes;
				u8 block_rgba[4 * 4 * 4];
				for (u32 by = 0; by < blocks_h; by++)
				{
					for (u32 bx = 0; bx < blocks_w; bx++)
					{
						const u8* cblock = src + usz(by) * src_pitch + bx * block_bytes;
						switch (gcm_format)
						{
						case CELL_GCM_TEXTURE_COMPRESSED_DXT1:  bcdec_bc1<false>(cblock, block_rgba, 4 * 4); break;
						case CELL_GCM_TEXTURE_COMPRESSED_DXT23: bcdec_bc2<false>(cblock, block_rgba, 4 * 4); break;
						case CELL_GCM_TEXTURE_COMPRESSED_DXT45: bcdec_bc3<false>(cblock, block_rgba, 4 * 4); break;
						default: break;
						}
						for (u32 ry = 0; ry < 4; ry++)
						{
							const u32 py = by * 4 + ry;
							if (py >= height) break;
							for (u32 rx = 0; rx < 4; rx++)
							{
								const u32 px = bx * 4 + rx;
								if (px >= width) continue;
								const u8* s = block_rgba + (ry * 4 + rx) * 4;
								store(px, py, s[0], s[1], s[2], s[3]);
							}
						}
					}
				}
				return true;
			}
			default:
				return false;
			}
		}
	} // namespace

	u64 hash_texture(u32 gcm_format, u16 width, u16 height, u16 mipmaps,
		const std::vector<rsx::subresource_layout>& layout)
	{
		// FNV-1a over the mip-0 source bytes, mixed with key metadata.
		constexpr u64 fnv_offset = 14695981039346656037ull;
		constexpr u64 fnv_prime  = 1099511628211ull;

		u64 h = fnv_offset;
		auto mix = [&](u64 v)
		{
			for (int i = 0; i < 8; i++)
			{
				h ^= (v >> (i * 8)) & 0xff;
				h *= fnv_prime;
			}
		};

		mix(gcm_format);
		mix(width);
		mix(height);
		mix(mipmaps);

		if (!layout.empty())
		{
			auto [ptr, size] = layout.front().data.raw();
			const u8* bytes = static_cast<const u8*>(ptr);
			if (bytes && size)
			{
				for (usz i = 0; i < size; i++)
				{
					h ^= bytes[i];
					h *= fnv_prime;
				}
			}
		}

		return h;
	}

	u64 hash_texture_cached(u32 rsx_addr, u32 gcm_format, u16 width, u16 height, u16 mipmaps,
		const std::vector<rsx::subresource_layout>& layout)
	{
		// Cheap fingerprint: metadata + a small head/tail sample of the source bytes.
		// Enough to notice a texture's contents changing without touching every byte.
		constexpr u64 fnv_offset = 14695981039346656037ull;
		constexpr u64 fnv_prime  = 1099511628211ull;
		u64 fp = fnv_offset;
		auto mix8 = [&](u64 v) { for (int i = 0; i < 8; i++) { fp ^= (v >> (i * 8)) & 0xff; fp *= fnv_prime; } };
		mix8(gcm_format); mix8(width); mix8(height); mix8(mipmaps);

		if (!layout.empty())
		{
			auto [ptr, size] = layout.front().data.raw();
			const u8* bytes = static_cast<const u8*>(ptr);
			if (bytes && size)
			{
				mix8(size);
				constexpr usz sample = 128;
				const usz head = std::min<usz>(size, sample);
				for (usz i = 0; i < head; i++)          { fp ^= bytes[i]; fp *= fnv_prime; }
				for (usz i = size - std::min<usz>(size, sample); i < size; i++) { fp ^= bytes[i]; fp *= fnv_prime; }
			}
		}

		{
			std::lock_guard lock(g_mutex);
			if (auto it = g_hash_cache.find(rsx_addr); it != g_hash_cache.end() && it->second.first == fp)
			{
				return it->second.second; // bytes unchanged -> reuse full hash
			}
		}

		const u64 full = hash_texture(gcm_format, width, height, mipmaps, layout);

		{
			std::lock_guard lock(g_mutex);
			g_hash_cache[rsx_addr] = { fp, full };
		}
		return full;
	}

	void dump_texture(u64 hash, u32 gcm_format, u16 width, u16 height, bool swizzled,
		const std::vector<rsx::subresource_layout>& layout)
	{
		if (layout.empty())
		{
			return;
		}

		{
			std::lock_guard lock(g_mutex);
			if (!g_dumped.insert(hash).second)
			{
				return; // already dumped this session
			}
		}

		std::vector<u8> rgba;
		if (!decode_to_rgba(gcm_format, width, height, swizzled, layout.front(), rgba))
		{
			tex_repl_log.trace("Skip dump of unsupported texture format 0x%x (%ux%u)", gcm_format, width, height);
			return;
		}

		const std::string dir = dump_dir();
		if (!fs::is_dir(dir) && !fs::create_path(dir))
		{
			tex_repl_log.error("Failed to create texture dump dir: %s", dir);
			return;
		}

		const std::string path = dir + hash_name(hash) + ".png";
		if (fs::exists(path))
		{
			return;
		}

		if (stbi_write_png(path.c_str(), width, height, 4, rgba.data(), int(width) * 4))
		{
			tex_repl_log.notice("Dumped texture %s (%ux%u, fmt 0x%x)", path, width, height, gcm_format);
		}
		else
		{
			tex_repl_log.error("Failed to write texture dump: %s", path);
		}
	}

	bool has_replacement_for_dims(u16 width, u16 height)
	{
		std::lock_guard lock(g_mutex);
		ensure_scanned();
		return g_avail_dims.count(pack_dims(width, height)) != 0;
	}

	bool get_replacement(u64 hash, u16 mip_count, replacement& out)
	{
		std::lock_guard lock(g_mutex);

		if (mip_count == 0)
		{
			mip_count = 1;
		}

		if (auto it = g_replacements.find(hash); it != g_replacements.end())
		{
			out.mips = &it->second;
			out.width = g_replacement_dims[hash].first;
			out.height = g_replacement_dims[hash].second;
			return true;
		}

		ensure_scanned();
		if (!g_avail_hashes.count(hash))
		{
			return false; // in-memory miss, no disk access
		}

		const std::string path = replace_dir() + hash_name(hash) + ".png";
		int w = 0, h = 0, comp = 0;
		stbi_uc* pixels = stbi_load(path.c_str(), &w, &h, &comp, 4); // force RGBA
		if (!pixels || w <= 0 || h <= 0)
		{
			if (pixels) stbi_image_free(pixels);
			tex_repl_log.error("Failed to decode replacement texture: %s", path);
			g_avail_hashes.erase(hash); // don't retry a file we can't decode
			return false;
		}

		// Convert RGBA -> A8R8G8B8 guest-order bytes ([A,R,G,B] per texel), which
		// is what the normal CELL_GCM_TEXTURE_A8R8G8B8 upload path expects.
		std::vector<u8> base(usz(w) * h * 4);
		for (usz i = 0; i < usz(w) * h; i++)
		{
			const u8 r = pixels[i * 4 + 0];
			const u8 g = pixels[i * 4 + 1];
			const u8 b = pixels[i * 4 + 2];
			const u8 a = pixels[i * 4 + 3];
			base[i * 4 + 0] = a;
			base[i * 4 + 1] = r;
			base[i * 4 + 2] = g;
			base[i * 4 + 3] = b;
		}
		stbi_image_free(pixels);

		// Build a mip chain so the replacement image has the same mip count as the
		// game's texture. Without this the cache sees a mip-count mismatch and
		// destroys+recreates the section every lookup (memory churn -> OOM).
		std::vector<std::vector<u8>> chain;
		chain.reserve(mip_count);
		chain.push_back(std::move(base));
		u32 cw = static_cast<u32>(w), ch = static_cast<u32>(h);
		while (chain.size() < mip_count && (cw > 1 || ch > 1))
		{
			chain.push_back(downscale_half(chain.back(), cw, ch));
			cw = std::max(1u, cw / 2);
			ch = std::max(1u, ch / 2);
		}

		auto& stored = g_replacements[hash];
		stored = std::move(chain);
		g_replacement_dims[hash] = { u16(w), u16(h) };

		out.mips = &stored;
		out.width = u16(w);
		out.height = u16(h);
		tex_repl_log.notice("Loaded replacement texture %s (%ux%u, %u mips)", path, w, h, static_cast<u32>(stored.size()));
		return true;
	}

	void reset()
	{
		std::lock_guard lock(g_mutex);
		g_title.clear();
		g_dumped.clear();
		g_replacements.clear();
		g_replacement_dims.clear();
		g_scanned = false;
		g_avail_hashes.clear();
		g_avail_dims.clear();
		g_hash_cache.clear();
	}
}
