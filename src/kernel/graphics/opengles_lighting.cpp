// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "foundation/address_space.hpp"
#include "foundation/userland_hle.hpp"
#include "kernel/opengles_hle.hpp"
#include "opengles_numeric.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <numbers>

namespace ilemu {
namespace {
    using Vector = std::array<float, 3>;

    float dot(const Vector& a, const Vector& b)
    {
        return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    }
    Vector cross(const Vector& a, const Vector& b)
    {
        return { a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2],
            a[0] * b[1] - a[1] * b[0] };
    }
    Vector unit(Vector v)
    {
        const float length = std::sqrt(dot(v, v));
        if (length > 0)
            for (auto& value : v)
                value /= length;
        return v;
    }

    float decode(std::uint32_t raw, bool fixed)
    {
        return fixed ? static_cast<float>(static_cast<std::int32_t>(raw)) /
                           65536.0F
                     : std::bit_cast<float>(raw);
    }
} // namespace

void OpenGlesHle::register_lighting(UserlandHleRegistry& registry)
{
    enum class Target { Light, Model, Material, Normal };
    const auto bind = [this, &registry](const char* name, Target target) {
        const std::string_view symbol(name);
        const bool query = symbol.starts_with("_glGet");
        const bool vector = symbol.ends_with("v");
        const bool fixed = symbol.ends_with("x") || symbol.ends_with("xv");
        registry.register_function("/OpenGLES.framework/OpenGLES", name,
            [this, target, query, vector, fixed](UserlandHleCall& call) {
                auto* context = current_context(call);
                if (!context) {
                    set_gl_error(call, gles_abi::invalid_operation);
                    return;
                }
                if (target == Target::Normal) {
                    for (std::size_t i = 0; i < 3; ++i)
                        context->current_normal[i] =
                            decode(call.argument(i), fixed);
                    return;
                }
                const auto param = target == Target::Model ? 0U : 1U;
                const auto pname = call.argument(param);
                auto& material = context->material;
                std::span<float> field;
                float two_side = context->light_model_two_side ? 1.0F : 0.0F;
                if (target == Target::Model) {
                    if (pname == gles_abi::light_model_ambient)
                        field = context->light_model_ambient;
                    else if (pname == gles_abi::light_model_two_side)
                        field = { &two_side, 1 };
                } else if (target == Target::Material) {
                    const auto face = call.argument(0);
                    if (face == gles_abi::front_and_back ||
                        (query && (face == gles_abi::front ||
                                      face == gles_abi::back))) {
                        switch (pname) {
                        case gles_abi::ambient:
                            field = material.ambient;
                            break;
                        case gles_abi::diffuse:
                            field = material.diffuse;
                            break;
                        case gles_abi::specular:
                            field = material.specular;
                            break;
                        case gles_abi::emission:
                            field = material.emission;
                            break;
                        case gles_abi::shininess:
                            field = { &material.shininess, 1 };
                            break;
                        case gles_abi::ambient_and_diffuse:
                            if (!query)
                                field = material.ambient;
                            break;
                        }
                    }
                } else {
                    const auto index = call.argument(0) - gles_abi::light0;
                    if (index < context->lights.size()) {
                        auto& light = context->lights[index];
                        switch (pname) {
                        case gles_abi::ambient:
                            field = light.ambient;
                            break;
                        case gles_abi::diffuse:
                            field = light.diffuse;
                            break;
                        case gles_abi::specular:
                            field = light.specular;
                            break;
                        case gles_abi::position:
                            field = light.position;
                            break;
                        case gles_abi::spot_direction:
                            field = light.spot_direction;
                            break;
                        case gles_abi::spot_exponent:
                            field = { &light.spot_exponent, 1 };
                            break;
                        case gles_abi::spot_cutoff:
                            field = { &light.spot_cutoff, 1 };
                            break;
                        case gles_abi::constant_attenuation:
                            field = { &light.constant_attenuation, 1 };
                            break;
                        case gles_abi::linear_attenuation:
                            field = { &light.linear_attenuation, 1 };
                            break;
                        case gles_abi::quadratic_attenuation:
                            field = { &light.quadratic_attenuation, 1 };
                            break;
                        }
                    }
                }
                if (field.empty() || (!vector && field.size() != 1)) {
                    set_gl_error(call, gles_abi::invalid_enum);
                    return;
                }
                const auto arg = call.argument(param + 1);
                if (vector &&
                    (!arg || arg > std::numeric_limits<std::uint32_t>::max() -
                                       (field.size() * 4 - 1))) {
                    set_gl_error(call, gles_abi::invalid_value);
                    return;
                }
                Vec4 values { };
                for (std::uint32_t i = 0; i < field.size(); ++i) {
                    if (query) {
                        if (!call.memory().write32(
                                arg + i * 4, encode_gles_real(field[i], fixed))) {
                            set_gl_error(call, gles_abi::invalid_value);
                            return;
                        }
                    } else if (vector) {
                        const auto raw = call.memory().read32(arg + i * 4);
                        if (!raw) {
                            set_gl_error(call, gles_abi::invalid_value);
                            return;
                        }
                        values[i] = decode(*raw, fixed);
                    } else {
                        values[i] = decode(arg, fixed);
                    }
                }
                if (query)
                    return;
                const auto v = values[0];
                if (((pname == gles_abi::shininess ||
                         pname == gles_abi::spot_exponent) &&
                        !(v >= 0 && v <= 128)) ||
                    (pname == gles_abi::spot_cutoff &&
                        !(v == 180 || (v >= 0 && v <= 90))) ||
                    (pname >= gles_abi::constant_attenuation &&
                        pname <= gles_abi::quadratic_attenuation &&
                        !(v >= 0))) {
                    set_gl_error(call, gles_abi::invalid_value);
                    return;
                }
                if (pname == gles_abi::light_model_two_side) {
                    context->light_model_two_side = v != 0;
                    return;
                }
                // A direction has implicit w=0, so translation only affects
                // positions.
                if (pname == gles_abi::position ||
                    pname == gles_abi::spot_direction)
                    values = context->modelview_matrix.transform(values);
                std::copy_n(values.begin(), field.size(), field.begin());
                if (pname == gles_abi::ambient_and_diffuse)
                    material.diffuse = values;
            });
    };
    for (auto name : { "_glLightf", "_glLightfv", "_glLightx", "_glLightxv",
             "_glGetLightfv", "_glGetLightxv" })
        bind(name, Target::Light);
    for (auto name : { "_glLightModelf", "_glLightModelfv", "_glLightModelx",
             "_glLightModelxv" })
        bind(name, Target::Model);
    for (auto name : { "_glMaterialf", "_glMaterialfv", "_glMaterialx",
             "_glMaterialxv", "_glGetMaterialfv", "_glGetMaterialxv" })
        bind(name, Target::Material);
    bind("_glNormal3f", Target::Normal);
    bind("_glNormal3x", Target::Normal);
}

OpenGlesHle::LightingDraw::NormalMatrix
OpenGlesHle::LightingDraw::make_normal_matrix(const GlesMatrix& matrix, bool rescale)
{
    // Cross products of the modelview columns give the cofactor columns.
    const auto& m = matrix.values();
    const Vec3 x { m[0], m[1], m[2] }, y { m[4], m[5], m[6] },
        z { m[8], m[9], m[10] };
    NormalMatrix result = { cross(y, z), cross(z, x), cross(x, y) };
    const float det = dot(x, result[0]);
    if (det == 0 || !std::isfinite(det)) {
        result = { x, y, z };
    } else {
        for (auto& column : result)
            for (auto& v : column)
                v /= det;
    }
    if (rescale) {
        const float length = std::sqrt(dot(result[2], result[2]));
        if (length > 0)
            for (auto& column : result)
                for (auto& v : column)
                    v /= length;
    }
    return result;
}

OpenGlesHle::LightingDraw::LightingDraw(
    const ContextState& ctx, std::uint32_t mode)
    : context(ctx)
    , normalize(ctx.enabled_capabilities.contains(gles_abi::normalize))
    , color_material(
          ctx.enabled_capabilities.contains(gles_abi::color_material))
    , two_side(
          ctx.light_model_two_side &&
          (mode == gles_abi::triangles || mode == gles_abi::triangle_strip ||
              mode == gles_abi::triangle_fan))
{
    const bool rescale = ctx.enabled_capabilities.contains(gles_abi::rescale_normal);
    normal_matrix = make_normal_matrix(ctx.modelview_matrix, rescale);
    if (ctx.enabled_capabilities.contains(gles_abi::matrix_palette_oes)) {
        for (std::size_t i = 0; i < palette_normals.size(); ++i)
            palette_normals[i] = make_normal_matrix(ctx.palette_matrices[i], rescale);
        normal_matrix = make_normal_matrix(GlesMatrix { }, false);
    }
    for (std::uint32_t i = 0; i < ctx.lights.size(); ++i) {
        if (!ctx.enabled_capabilities.contains(gles_abi::light0 + i))
            continue;
        const auto& light = ctx.lights[i];
        const auto& p = light.position;
        Vec3 position { p[0], p[1], p[2] };
        if (p[3] == 0)
            position = unit(position);
        else
            for (auto& v : position)
                v /= p[3];
        bool specular = false;
        for (std::size_t c = 0; c < 3; ++c)
            specular |= light.specular[c] != 0 && ctx.material.specular[c] != 0;
        const auto cutoff = light.spot_cutoff == 90
                                ? 0.0F
                                : std::cos(light.spot_cutoff *
                                           std::numbers::pi_v<float> / 180.0F);
        active[count++] = { &light, position, unit(light.spot_direction),
            cutoff, specular };
    }
}

void OpenGlesHle::LightingDraw::shade(GlesRasterVertex& vertex, Vec3 normal)
{
    Vec3 n { };
    for (std::size_t i = 0; i < 3; ++i)
        for (std::size_t j = 0; j < 3; ++j)
            n[i] += normal_matrix[j][i] * normal[j];
    if (normalize)
        n = unit(n);

    const auto& mat = context.material;
    const auto& ambient = color_material ? vertex.color : mat.ambient;
    const auto& diffuse = color_material ? vertex.color : mat.diffuse;
    Vec4 front { 0, 0, 0, std::clamp(diffuse[3], 0.0F, 1.0F) };
    for (std::size_t c = 0; c < 3; ++c)
        front[c] =
            mat.emission[c] + context.light_model_ambient[c] * ambient[c];
    auto back = front;
    for (std::size_t i = 0; i < count; ++i) {
        const auto& source = active[i];
        const auto& light = *source.light;
        auto l = source.position;
        float factor = 1;
        if (light.position[3] != 0) {
            for (std::size_t c = 0; c < 3; ++c)
                l[c] -= vertex.position[c];
            const float d = std::sqrt(dot(l, l));
            if (d > 0)
                for (auto& v : l)
                    v /= d;
            const float denominator = light.constant_attenuation +
                                      d * (light.linear_attenuation +
                                              d * light.quadratic_attenuation);
            if (denominator <= 0)
                continue;
            factor = 1.0F / denominator;
        }
        if (light.spot_cutoff != 180) {
            const float cosine = -dot(l, source.direction);
            if (cosine < source.cutoff)
                continue;
            factor *= std::pow(cosine, light.spot_exponent);
        }
        const float nl = dot(n, l);
        float nh = 0;
        if (source.specular && (nl > 0 || (two_side && nl < 0))) {
            l[2] += 1;
            nh = dot(n, unit(l));
        }
        const auto accumulate = [&](Vec4& color, float sign) {
            const float lambert = std::max(0.0F, sign * nl);
            const float spec =
                source.specular && lambert > 0
                    ? std::pow(std::max(0.0F, sign * nh), mat.shininess)
                    : 0.0F;
            for (std::size_t c = 0; c < 3; ++c)
                color[c] +=
                    factor * (light.ambient[c] * ambient[c] +
                                 light.diffuse[c] * diffuse[c] * lambert +
                                 light.specular[c] * mat.specular[c] * spec);
        };
        accumulate(front, 1);
        if (two_side)
            accumulate(back, -1);
    }
    for (std::size_t c = 0; c < 3; ++c) {
        front[c] = std::clamp(front[c], 0.0F, 1.0F);
        if (two_side)
            back[c] = std::clamp(back[c], 0.0F, 1.0F);
    }
    vertex.color = front;
    if (two_side)
        back_colors.push_back(back);
}

void OpenGlesHle::LightingDraw::select_faces(
    std::vector<GlesRasterVertex>& vertices, std::uint32_t& mode, bool eye_space) const
{
    // Shared strip/fan vertices can belong to faces of opposite winding.
    std::vector<GlesRasterVertex> expanded;
    const bool shared = mode != gles_abi::triangles;
    if (shared && vertices.size() >= 3)
        expanded.reserve(3 * (vertices.size() - 2));
    for (std::size_t i = 0; i + 2 < vertices.size(); i += shared ? 1U : 3U) {
        std::size_t a = mode == gles_abi::triangle_fan ? 0 : i, b = i + 1;
        if (mode == gles_abi::triangle_strip && (i & 1U))
            std::swap(a, b);
        const auto projected = [&](std::size_t index) {
            const auto& p = vertices[index].position;
            return eye_space ? context.projection_matrix.transform(p) : p;
        };
        const auto p = projected(a);
        const auto q = projected(b);
        const auto r = projected(i + 2);
        // Homogeneous signed area preserves winding through clip-space
        // clipping.
        const float area = dot({ p[0], p[1], p[3] },
            cross({ q[0], q[1], q[3] }, { r[0], r[1], r[3] }));
        const bool back = context.front_face == gles_abi::counter_clockwise
                              ? area < 0
                              : area > 0;
        for (auto index : { a, b, i + 2 }) {
            auto& output = shared ? expanded.emplace_back(vertices[index])
                                  : vertices[index];
            if (back)
                output.color = back_colors[index];
        }
    }
    if (shared) {
        vertices = std::move(expanded);
        mode = gles_abi::triangles;
    }
}
} // namespace ilemu
