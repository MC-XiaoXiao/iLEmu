// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Encode emulated image-device output through the host JPEG codec.

#include "media/jpeg_encoder.hpp"

#include <bit>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <vector>

extern "C" {
#include <jpeglib.h>
}

namespace ilemu {
namespace {

    struct Encoder {
        jpeg_error_mgr errors { };
        std::jmp_buf recovery;
        jpeg_compress_struct data { };
        unsigned char* bytes { };
        unsigned long size { };

        ~Encoder()
        {
            jpeg_destroy_compress(&data);
            std::free(bytes);
        }
    };

    extern "C" void jpeg_error_exit(j_common_ptr context)
    {
        auto* owner = reinterpret_cast<Encoder*>(context->err);
        std::longjmp(owner->recovery, 1);
    }

    // Keep mutable libjpeg state in the caller, outside the setjmp frame.
    bool encode(Encoder& owner, std::span<const std::uint32_t> pixels,
        std::uint32_t width, std::uint32_t height, int quality,
        std::uint32_t stride)
    {
        auto& data = owner.data;
        data.err = jpeg_std_error(&owner.errors);
        owner.errors.error_exit = jpeg_error_exit;
        if (setjmp(owner.recovery) != 0)
            return false;

        jpeg_create_compress(&data);
        jpeg_mem_dest(&data, &owner.bytes, &owner.size);
        data.image_width = width;
        data.image_height = height;
#if defined(JCS_EXTENSIONS) && BITS_IN_JSAMPLE == 8
        data.in_color_space = std::endian::native == std::endian::little
                                  ? JCS_EXT_BGRX
                                  : JCS_EXT_XRGB;
        constexpr auto components = 4;
#else
        data.in_color_space = JCS_RGB;
        constexpr auto components = 3;
#endif
        data.input_components = components;
        jpeg_set_defaults(&data);
        jpeg_set_quality(&data, quality, TRUE);
        jpeg_start_compress(&data, TRUE);

        // The photo already owns an ARGB snapshot. Only the portable
        // libjpeg path needs an additional row of RGB samples.
        JSAMPROW row = nullptr;
        if constexpr (components == 3) {
            row = data.mem->alloc_sarray(reinterpret_cast<j_common_ptr>(&data),
                JPOOL_IMAGE, width * 3U, 1)[0];
        }
        while (data.next_scanline < height) {
            const auto* source =
                pixels.data() +
                static_cast<std::size_t>(data.next_scanline) * stride;
            if constexpr (components == 4) {
                // jpeg_write_scanlines takes a non-const input pointer.
                row = reinterpret_cast<JSAMPROW>(
                    const_cast<std::uint32_t*>(source));
            } else {
                for (std::uint32_t x = 0; x < width; ++x) {
                    row[3U * x] =
                        static_cast<JSAMPLE>((source[x] >> 16U) & 0xffU);
                    row[3U * x + 1U] =
                        static_cast<JSAMPLE>((source[x] >> 8U) & 0xffU);
                    row[3U * x + 2U] = static_cast<JSAMPLE>(source[x] & 0xffU);
                }
            }
            if (jpeg_write_scanlines(&data, &row, 1U) != 1U)
                return false;
        }
        jpeg_finish_compress(&data);
        return true;
    }

} // namespace

std::optional<std::vector<std::byte>> encode_jpeg_argb(
    std::span<const std::uint32_t> pixels, std::uint32_t width,
    std::uint32_t height, int quality, std::uint32_t stride)
{
    if (!stride)
        stride = width;
    if (!width || !height || width > JPEG_MAX_DIMENSION ||
        height > JPEG_MAX_DIMENSION || stride < width ||
        static_cast<std::uint64_t>(height - 1U) * stride + width !=
            pixels.size())
        return std::nullopt;

    Encoder encoder;
    if (!encode(encoder, pixels, width, height, quality, stride))
        return std::nullopt;
    const auto* bytes = reinterpret_cast<const std::byte*>(encoder.bytes);
    return std::vector<std::byte>(bytes, bytes + encoder.size);
}

} // namespace ilemu
