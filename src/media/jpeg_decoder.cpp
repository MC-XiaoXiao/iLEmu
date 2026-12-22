// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Decode guest JPEG surfaces through the host codec.

#include "media/jpeg_decoder.hpp"

#include <bit>
#include <csetjmp>
#include <cstdio>

extern "C" {
#include <jpeglib.h>
}

namespace ilemu {
namespace {

    constexpr std::uint64_t maximum_pixels = 8U * 1024U * 1024U;

    struct Decoder {
        jpeg_error_mgr errors { };
        std::jmp_buf recovery;
        jpeg_decompress_struct data { };

        ~Decoder() { jpeg_destroy_decompress(&data); }
    };

    extern "C" void jpeg_decode_failure(j_common_ptr context)
    {
        auto* decoder = reinterpret_cast<Decoder*>(context->err);
        std::longjmp(decoder->recovery, 1);
    }

    extern "C" void jpeg_decode_message(j_common_ptr context, int level)
    {
        // In particular, never accept libjpeg's synthetic EOI on a short input.
        if (level < 0)
            jpeg_decode_failure(context);
    }

    // The owner and output live in the caller. A libjpeg error must never
    // jump past the destructor of a C++ object or leave a partial image.
    bool decode(Decoder& owner, std::span<const std::byte> encoded,
        std::uint32_t width, std::uint32_t height,
        std::vector<std::uint32_t>& pixels)
    {
        auto& data = owner.data;
        data.err = jpeg_std_error(&owner.errors);
        owner.errors.error_exit = jpeg_decode_failure;
        owner.errors.emit_message = jpeg_decode_message;
        if (setjmp(owner.recovery) != 0)
            return false;

        jpeg_create_decompress(&data);
        jpeg_mem_src(&data,
            reinterpret_cast<const unsigned char*>(encoded.data()),
            static_cast<unsigned long>(encoded.size()));
        if (jpeg_read_header(&data, TRUE) != JPEG_HEADER_OK ||
            data.image_width != width || data.image_height != height ||
            data.data_precision != 8 || data.arith_code ||
            jpeg_has_multiple_scans(&data) ||
            (data.jpeg_color_space != JCS_YCbCr &&
                data.jpeg_color_space != JCS_RGB &&
                data.jpeg_color_space != JCS_GRAYSCALE)) {
            return false;
        }
#if defined(JCS_ALPHA_EXTENSIONS) && BITS_IN_JSAMPLE == 8
        data.out_color_space = std::endian::native == std::endian::little
                                   ? JCS_EXT_BGRA
                                   : JCS_EXT_ARGB;
        constexpr auto components = 4;
#else
        data.out_color_space = JCS_RGB;
        constexpr auto components = 3;
#endif
        if (!jpeg_start_decompress(&data) || data.output_width != width ||
            data.output_height != height ||
            data.output_components != components)
            return false;

        pixels.resize(static_cast<std::size_t>(width) * height);
        JSAMPARRAY rgb = nullptr;
        if constexpr (components == 3) {
            rgb = data.mem->alloc_sarray(reinterpret_cast<j_common_ptr>(&data),
                JPOOL_IMAGE, width * 3U, 1);
        }
        while (data.output_scanline < height) {
            auto* output =
                pixels.data() +
                static_cast<std::size_t>(data.output_scanline) * width;
            JSAMPROW row =
                components == 4 ? reinterpret_cast<JSAMPROW>(output) : rgb[0];
            if (jpeg_read_scanlines(&data, &row, 1) != 1)
                return false;
            if constexpr (components == 3) {
                for (std::uint32_t x = 0; x < width; ++x) {
                    output[x] =
                        0xff000000U |
                        (static_cast<std::uint32_t>(row[3U * x]) << 16U) |
                        (static_cast<std::uint32_t>(row[3U * x + 1U]) << 8U) |
                        row[3U * x + 2U];
                }
            }
        }
        return jpeg_finish_decompress(&data) != 0;
    }

} // namespace

std::optional<std::vector<std::uint32_t>> decode_jpeg_argb(
    std::span<const std::byte> encoded, std::uint32_t width,
    std::uint32_t height)
{
    if (encoded.empty() || encoded.size() > maximum_jpeg_input_bytes ||
        width == 0 || height == 0 ||
        static_cast<std::uint64_t>(width) * height > maximum_pixels)
        return std::nullopt;

    Decoder decoder;
    std::vector<std::uint32_t> pixels;
    if (!decode(decoder, encoded, width, height, pixels))
        return std::nullopt;
    return pixels;
}

} // namespace ilemu
