// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Resolve application presentation size and orientation from bundle
// metadata.

#include "foundation/application_display.hpp"
#include "foundation/rootfs_path_resolver.hpp"

#include <mutex>
#include <sys/stat.h>
#include <unordered_map>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <system_error>

#if defined(ILEMU_HAS_LIBPLIST)
#include <plist/plist.h>
#endif

namespace ilemu {
namespace {

    std::optional<DisplayOrientation> parse_orientation(std::string_view value)
    {
        if (value == "UIInterfaceOrientationPortrait")
            return DisplayOrientation::Portrait;
        if (value == "UIInterfaceOrientationPortraitUpsideDown")
            return DisplayOrientation::PortraitUpsideDown;
        if (value == "UIInterfaceOrientationLandscapeLeft")
            return DisplayOrientation::LandscapeLeft;
        if (value == "UIInterfaceOrientationLandscapeRight")
            return DisplayOrientation::LandscapeRight;
        return std::nullopt;
    }

    bool tablet_sized(DisplayGeometry geometry)
    {
        return geometry.valid() &&
               std::min(geometry.width, geometry.height) > 480U;
    }

#if defined(ILEMU_HAS_LIBPLIST)
    struct FileStamp {
        dev_t device;
        ino_t inode;
        off_t size;
        std::int64_t mtime, mtime_ns, ctime, ctime_ns;
        bool operator==(const FileStamp&) const = default;
    };

    std::optional<FileStamp> stamp(const std::filesystem::path& path)
    {
        struct stat st {};
        if (::stat(path.c_str(), &st) || !S_ISREG(st.st_mode))
            return {};
        return FileStamp { st.st_dev, st.st_ino, st.st_size, st.st_mtim.tv_sec,
            st.st_mtim.tv_nsec, st.st_ctim.tv_sec, st.st_ctim.tv_nsec };
    }
#endif

    // A number of pre-iOS 3 applications did not put an orientation key in
    // their top-level manifest.  Their UIKit/OpenFeint resource profile is
    // nevertheless explicit in the bundle layout (for example, an
    // iPhone_Landscape resource bundle).  Treat a single, unambiguous resource
    // orientation as a capability; never let a landscape-only helper coexist
    // with a portrait profile and then guess which one the application wanted.
    std::optional<DisplayOrientation> resource_bundle_orientation(
        const std::filesystem::path& app_bundle)
    {
        bool landscape = false;
        bool portrait = false;
        std::error_code error;
        std::filesystem::directory_iterator entries { app_bundle, error };
        const std::filesystem::directory_iterator end;
        for (; !error && entries != end; entries.increment(error)) {
            const auto filename = entries->path().filename().string();
            std::string lowercase;
            lowercase.reserve(filename.size());
            for (const auto character : filename) {
                lowercase.push_back(static_cast<char>(
                    std::tolower(static_cast<unsigned char>(character))));
            }
            if (lowercase.size() < 7U ||
                lowercase.compare(lowercase.size() - 7U, 7U, ".bundle") != 0)
                continue;
            std::error_code entry_error;
            if (!entries->is_directory(entry_error))
                continue;
            landscape =
                landscape || lowercase.find("landscape") != std::string::npos;
            portrait =
                portrait || lowercase.find("portrait") != std::string::npos;
        }
        if (!error && landscape && !portrait)
            return DisplayOrientation::LandscapeLeft;
        return std::nullopt;
    }

#if defined(ILEMU_HAS_LIBPLIST)
    class PlistOwner {
    public:
        explicit PlistOwner(plist_t node = nullptr)
            : node_ { node }
        {
        }
        ~PlistOwner()
        {
            if (node_ != nullptr)
                plist_free(node_);
        }
        PlistOwner(const PlistOwner&) = delete;
        PlistOwner& operator=(const PlistOwner&) = delete;
        [[nodiscard]] plist_t get() const { return node_; }

    private:
        plist_t node_ { };
    };

    std::optional<DisplayOrientation> plist_orientation(plist_t root)
    {
        const auto read_string =
            [](plist_t node) -> std::optional<DisplayOrientation> {
            if (node == nullptr || plist_get_node_type(node) != PLIST_STRING)
                return std::nullopt;
            std::uint64_t length { };
            const auto* value = plist_get_string_ptr(node, &length);
            if (value == nullptr)
                return std::nullopt;
            return parse_orientation(
                std::string_view { value, static_cast<std::size_t>(length) });
        };

        if (const auto value = read_string(
                plist_dict_get_item(root, "UIInterfaceOrientation")))
            return value;
        // UISupportedInterfaceOrientations is a capability set, not a request
        // for the application's initial orientation. UIKit owns selection
        // within that set; choosing the first parseable member here can rotate
        // an application merely because an earlier capability is unknown to
        // this host.
        return std::nullopt;
    }

    bool plist_is_iphone_only(plist_t root)
    {
        const auto families = plist_dict_get_item(root, "UIDeviceFamily");
        if (families == nullptr || plist_get_node_type(families) != PLIST_ARRAY)
            return false;
        bool iphone = false;
        bool ipad = false;
        for (std::uint32_t index = 0; index < plist_array_get_size(families);
            ++index) {
            const auto family = plist_array_get_item(families, index);
            if (family == nullptr || plist_get_node_type(family) != PLIST_UINT)
                continue;
            std::uint64_t value { };
            plist_get_uint_val(family, &value);
            iphone = iphone || value == 1U;
            ipad = ipad || value == 2U;
        }
        return iphone && !ipad;
    }

    struct ManifestMetadata {
        std::optional<DisplayOrientation> orientation;
        bool iphone_only;
    };

    std::optional<ManifestMetadata> read_manifest(
        const std::filesystem::path& path, off_t size)
    {
        if (size <= 0 || size > std::numeric_limits<std::uint32_t>::max())
            return std::nullopt;
        std::ifstream input { path, std::ios::binary };
        if (!input)
            return std::nullopt;
        std::string bytes(static_cast<std::size_t>(size), '\0');
        if (!input.read(bytes.data(), static_cast<std::streamsize>(size)))
            return std::nullopt;
        plist_t parsed = nullptr;
        plist_format_t format = PLIST_FORMAT_NONE;
        const auto error = plist_from_memory(bytes.data(),
            static_cast<std::uint32_t>(bytes.size()), &parsed, &format);
        PlistOwner root { parsed };
        if (error != PLIST_ERR_SUCCESS || !parsed || plist_get_node_type(parsed) != PLIST_DICT)
            return std::nullopt;
        return ManifestMetadata { plist_orientation(parsed), plist_is_iphone_only(parsed) };
    }

    std::optional<ManifestMetadata> manifest_metadata(const std::filesystem::path& path)
    {
        const auto before = stamp(path);
        if (!before)
            return std::nullopt;
        struct Entry {
            FileStamp generation;
            ManifestMetadata metadata;
            std::uint64_t used;
        };
        static std::mutex mutex;
        static std::unordered_map<std::string, Entry> cache;
        static std::uint64_t clock;
        {
            const std::lock_guard lock { mutex };
            auto it = cache.find(path.native());
            if (it != cache.end() && it->second.generation == *before) {
                it->second.used = ++clock;
                return it->second.metadata;
            }
        }
        const auto result = read_manifest(path, before->size);
        if (result && before == stamp(path)) {
            const std::lock_guard lock { mutex };
            if (cache.size() >= 256 && !cache.contains(path.native()))
                cache.erase(std::ranges::min_element(cache, {},
                    [](const auto& e) { return e.second.used; }));
            cache.insert_or_assign(path.native(), Entry { *before, *result, ++clock });
        }
        return result;
    }
#endif
} // namespace

ApplicationDisplayMetadata application_display_metadata(
    const std::filesystem::path& rootfs, std::string_view executable_path)
{
    if (rootfs.empty() || executable_path.empty())
        return {};
    const auto guest = std::filesystem::path { executable_path }.parent_path();
    const RootfsPathResolver resolver { rootfs };
    ApplicationDisplayMetadata result;
#if defined(ILEMU_HAS_LIBPLIST)
    const auto path = resolver.resolve((guest / "Info.plist").native());
    if (const auto manifest = manifest_metadata(path)) {
        result.iphone_only = manifest->iphone_only;
        if (manifest->orientation) {
            result.orientation = *manifest->orientation;
            return result;
        }
    }
#endif
    // A resource symlink's target can change without touching the bundle.
    // Retry inference on every fallback, including after an enumeration error.
    result.orientation = resource_bundle_orientation(resolver.resolve(guest.native()))
        .value_or(DisplayOrientation::Portrait);
    return result;
}

ApplicationDisplay ApplicationDisplayMetadata::profile(DisplayGeometry geometry) const
{
    if (iphone_only && tablet_sized(geometry))
        return { ApplicationDisplayMode::IPhoneCompatibility1x, default_display_geometry };
    return {};
}

ApplicationDisplay detect_application_display(
    const std::filesystem::path& rootfs, std::string_view executable_path,
    DisplayGeometry user_interface_geometry)
{
    if (!tablet_sized(user_interface_geometry))
        return {};
    return application_display_metadata(rootfs, executable_path).profile(user_interface_geometry);
}

DisplayGeometry application_display_geometry(
    const ApplicationDisplay& profile, DisplayGeometry output)
{
    if (profile.kind != ApplicationDisplayMode::Native &&
        profile.logical_geometry.valid()) {
        return profile.logical_geometry;
    }
    return output;
}

DisplayViewport application_display_viewport(
    const ApplicationDisplay& profile, DisplayGeometry output)
{
    if (!output.valid())
        return { };
    if (profile.kind == ApplicationDisplayMode::Native ||
        !profile.logical_geometry.valid()) {
        return { 0, 0, output.width, output.height };
    }
    if (profile.logical_geometry.width <= output.width &&
        profile.logical_geometry.height <= output.height) {
        return { static_cast<std::int32_t>(
                     (output.width - profile.logical_geometry.width) / 2U),
            static_cast<std::int32_t>(
                (output.height - profile.logical_geometry.height) / 2U),
            profile.logical_geometry.width, profile.logical_geometry.height };
    }
    return fit_display_viewport(profile.logical_geometry, output);
}

std::vector<std::uint32_t> compose_application_display_pixels(
    const ApplicationDisplay& profile, DisplayGeometry source,
    DisplayGeometry output, std::span<const std::uint32_t> pixels)
{
    if (!source.valid() || !output.valid() ||
        pixels.size() != source.pixel_count()) {
        return { };
    }
    if (profile.kind == ApplicationDisplayMode::Native) {
        if (source.width != output.width || source.height != output.height)
            return { };
        return { pixels.begin(), pixels.end() };
    }
    if (!profile.logical_geometry.valid())
        return { };
    const auto viewport = application_display_viewport(profile, output);
    const auto source_width =
        std::min(profile.logical_geometry.width, source.width);
    const auto source_height =
        std::min(profile.logical_geometry.height, source.height);
    if (viewport.width == 0U || viewport.height == 0U || source_width == 0U ||
        source_height == 0U || viewport.x < 0 || viewport.y < 0 ||
        viewport.width > output.width || viewport.height > output.height ||
        static_cast<std::uint32_t>(viewport.x) >
            output.width - viewport.width ||
        static_cast<std::uint32_t>(viewport.y) >
            output.height - viewport.height) {
        return { };
    }
    std::vector<std::uint32_t> composed(output.pixel_count(), 0xff000000U);
    for (std::uint32_t y = 0; y < viewport.height; ++y) {
        const auto source_y = std::min(
            source_height - 1U,
            static_cast<std::uint32_t>(static_cast<std::uint64_t>(y) *
                                        source_height / viewport.height));
        for (std::uint32_t x = 0; x < viewport.width; ++x) {
            const auto source_x = std::min(
                source_width - 1U,
                static_cast<std::uint32_t>(static_cast<std::uint64_t>(x) *
                                            source_width / viewport.width));
            composed[static_cast<std::size_t>(viewport.y +
                                               static_cast<std::int32_t>(y)) *
                         output.width +
                     static_cast<std::uint32_t>(viewport.x) + x] =
                pixels[static_cast<std::size_t>(source_y) * source.width +
                       source_x];
        }
    }
    return composed;
}

DisplayOrientation detect_application_display_orientation(
    const std::filesystem::path& rootfs, std::string_view executable_path)
{
    return application_display_metadata(rootfs, executable_path).orientation;
}

const char* display_orientation_name(DisplayOrientation orientation)
{
    switch (orientation) {
    case DisplayOrientation::Portrait:
        return "portrait";
    case DisplayOrientation::PortraitUpsideDown:
        return "portrait-upside-down";
    case DisplayOrientation::LandscapeLeft:
        return "landscape-left";
    case DisplayOrientation::LandscapeRight:
        return "landscape-right";
    }
    return "portrait";
}

std::vector<std::uint32_t> orient_display_pixels(
    DisplayGeometry source_geometry, std::span<const std::uint32_t> pixels,
    DisplayOrientation orientation)
{
    if (!source_geometry.valid() ||
        pixels.size() != source_geometry.pixel_count())
        return { };
    const auto output_geometry =
        is_landscape(orientation)
            ? DisplayGeometry { source_geometry.height, source_geometry.width }
            : source_geometry;
    std::vector<std::uint32_t> output(output_geometry.pixel_count());
    const auto source_at = [&](std::uint32_t x, std::uint32_t y) {
        return pixels[static_cast<std::size_t>(y) * source_geometry.width + x];
    };
    for (std::uint32_t y = 0; y < output_geometry.height; ++y) {
        for (std::uint32_t x = 0; x < output_geometry.width; ++x) {
            std::uint32_t source_x { };
            std::uint32_t source_y { };
            switch (orientation) {
            case DisplayOrientation::Portrait:
                source_x = x;
                source_y = y;
                break;
            case DisplayOrientation::PortraitUpsideDown:
                source_x = source_geometry.width - 1U - x;
                source_y = source_geometry.height - 1U - y;
                break;
            case DisplayOrientation::LandscapeLeft:
                source_x = y;
                source_y = source_geometry.height - 1U - x;
                break;
            case DisplayOrientation::LandscapeRight:
                source_x = source_geometry.width - 1U - y;
                source_y = x;
                break;
            }
            output[static_cast<std::size_t>(y) * output_geometry.width + x] =
                source_at(source_x, source_y);
        }
    }
    return output;
}

} // namespace ilemu
