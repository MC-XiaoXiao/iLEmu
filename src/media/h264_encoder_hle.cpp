// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "h264_encoder_hle.hpp"
#include "camera_encoder.hpp"

#include "foundation/address_space.hpp"
#include "foundation/cpu.hpp"
#include "foundation/output.hpp"
#include "foundation/userland_hle.hpp"
#include "media/video_encoder.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <memory>
#include <string>

namespace ilemu {
namespace {
    using Word = std::uint32_t;
    struct EncoderPlugin {
        const char *image, *start, *encode, *complete, *finalize;
    };
    constexpr EncoderPlugin h2 { "/VideoEncoders/H264H2.videoencoder",
        "__ZL32H264VideoEncoderFIG_StartSessionP20OpaqueVTVideoEncoder"
        "P27OpaqueVTVideoEncoderSession17CMVideoDimensionsPK13__CFAllocator",
        "__ZL31H264VideoEncoderFIG_EncodeFrameP20OpaqueVTVideoEncoder"
        "P25OpaqueVTVideoEncoderFrameP10__CVBuffer6CMTimeS5_PK14__"
        "CFDictionaryPm",
        "__ZL34H264VideoEncoderFIG_"
        "CompleteFramesP20OpaqueVTVideoEncoder6CMTime",
        "__ZL28H264VideoEncoderFIG_FinalizeP18OpaqueCMBaseObject" };
    constexpr auto fig_finalize =
        "__ZL28H264VideoEncoderFIG_FinalizeP19OpaqueFigBaseObject";
    constexpr EncoderPlugin h4 { "/VideoEncoders/H264H4.videoencoder",
        "__ZL19VXE380_StartSessionP20OpaqueVTVideoEncoder"
        "P27OpaqueVTVideoEncoderSession17CMVideoDimensionsPK13__CFAllocator",
        "__ZL18VXE380_EncodeFrameP20OpaqueVTVideoEncoder"
        "P25OpaqueVTVideoEncoderFrameP10__CVBuffer6CMTimeS5_PK14__"
        "CFDictionaryPm",
        "__ZL21VXE380_CompleteFramesP20OpaqueVTVideoEncoder6CMTime",
        "__ZL15VXE380_FinalizeP18OpaqueCMBaseObject" };
    constexpr auto atoms_key =
        "_kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms";
    constexpr auto force_key = "_kVTEncodeFrameOptionKey_ForceKeyFrame";
    constexpr auto not_sync_key = "_kCMSampleAttachmentKey_NotSync";
    constexpr auto key_callbacks = "_kCFTypeDictionaryKeyCallBacks";
    constexpr auto value_callbacks = "_kCFTypeDictionaryValueCallBacks";
    constexpr auto boolean_true = "_kCFBooleanTrue";
    constexpr Word failed =
        static_cast<Word>(-12915); // kVTVideoEncoderMalfunctionErr
    constexpr Word invalid = static_cast<Word>(-12902); // kVTParameterErr
    constexpr Word format_420v = 0x34323076, format_420f = 0x34323066;
    constexpr Word avc1 = 0x61766331;
    constexpr std::array core_video { "_CVPixelBufferGetWidth",
        "_CVPixelBufferGetHeight", "_CVPixelBufferGetPixelFormatType",
        "_CVPixelBufferLockBaseAddress", "_CVPixelBufferGetBaseAddressOfPlane",
        "_CVPixelBufferGetBytesPerRowOfPlane",
        "_CVPixelBufferUnlockBaseAddress" };
    constexpr std::array core_media { "_CMBlockBufferCreateWithMemoryBlock",
        "_CMBlockBufferGetDataPointer", "_CMSampleBufferCreate",
        "_CMSampleBufferGetSampleAttachmentsArray" };
    constexpr std::array video_toolbox {
        "_VTEncoderSessionCreateVideoFormatDescription",
        "_VTEncoderSessionEmitEncodedFrame"
    };
    constexpr std::array core_foundation { "_CFStringCreateWithCString",
        "_CFDataCreate", "_CFDictionaryCreate", "_CFArrayGetValueAtIndex",
        "_CFDictionaryGetValue", "_CFDictionarySetValue", "_CFRelease" };

    struct Session {
        Word session, width, height;
        Word description { };
        std::unique_ptr<VideoEncoder> codec;
        CoreMediaHle::CameraSource source;
        std::unique_ptr<CameraEncoder> camera;
        std::uint64_t start_pts { }, sensor_epoch { }, samples { };
        Word timescale { };
        std::vector<std::uint8_t> pixels;
        bool busy { };
        bool full_range { };
    };

    // All guest objects belong to the native encoder session. Only the
    // compressed access unit crosses the host boundary. The guest still owns
    // the sample timeline, callback delivery, file writing and album import.
    class EncodeFrame : public std::enable_shared_from_this<EncodeFrame> {
    public:
        explicit EncodeFrame(std::shared_ptr<Session> session)
            : session_ { std::move(session) }
        {
        }

        void start(UserlandHleCall& call)
        {
            auto& sp = call.cpu().registers()[13];
            frame_ = call.argument(1);
            buffer_ = call.argument(2);
            const auto options = call.argument(15);
            if (!frame_ || !buffer_ || session_->busy || sp < stack_size ||
                !call.memory().accessible(sp - stack_size, stack_size,
                    MemoryPermission::Read | MemoryPermission::Write)) {
                call.set_return(invalid);
                return;
            }
            // Apple ARMv7 passes CMTime as six consecutive words, with
            // presentationTimeStamp starting in r3. There are no B frames.
            std::array<Word, 18> timing { };
            for (Word i = 0; i < 6; ++i) {
                timing[i] = call.argument(9 + i);
                timing[6 + i] = timing[12 + i] = call.argument(3 + i);
            }
            timing_ = timing;
            stack_ = sp - stack_size;
            if (!call.memory().copy_in(stack_ + timing_offset,
                    std::as_bytes(std::span { timing }))) {
                call.set_return(invalid);
                return;
            }
            sp = stack_;
            session_->busy = true;
            if (const auto key = object(call, force_key); options && key)
                return invoke(call, "_CFDictionaryGetValue", { options, key },
                    Step::KeyFrame);
            invoke(call, "_CVPixelBufferGetWidth", { buffer_ }, Step::Width);
        }

    private:
        // The largest call uses eight stack arguments, followed by scratch
        // words, CMSampleTimingInfo and the small AVC configuration record.
        static constexpr Word stack_size = 1024;
        static constexpr Word timing_offset = 64;
        static constexpr Word config_offset = 144;
        enum class Step {
            KeyFrame,
            Width,
            Height,
            Format,
            Lock,
            Base,
            Stride,
            Unlock,
            Config,
            AtomName,
            Atoms,
            Extensions,
            Description,
            Block,
            Data,
            Sample,
            Attachments,
            Dictionary,
            SetNotSync,
            Emit,
            Cleanup
        };

        void invoke(UserlandHleCall& call, std::string_view name,
            std::initializer_list<Word> args, Step step)
        {
            auto& registers = call.cpu().registers();
            const std::span values { args.begin(), args.size() };
            std::copy_n(values.begin(), std::min<std::size_t>(4, values.size()),
                registers.begin());
            if ((values.size() <= 4 || call.memory().copy_in(stack_,
                                           std::as_bytes(values.subspan(4)))) &&
                call.call_guest_function(name,
                    [self = shared_from_this(), step](UserlandHleCall& ready) {
                        self->advance(ready, step);
                    }))
                return;
            // A failed continuation cannot be used for further guest cleanup.
            finish(call, failed);
        }

        void finish(UserlandHleCall& call, Word status)
        {
            call.cpu().registers()[13] = stack_ + stack_size;
            session_->busy = false;
            call.set_return(status);
        }

        void cleanup(UserlandHleCall& call)
        {
            if (!owned_.empty()) {
                const auto object = owned_.back();
                owned_.pop_back();
                return invoke(call, "_CFRelease", { object }, Step::Cleanup);
            }
            finish(call, status_);
        }

        static Word object(UserlandHleCall& call, const char* name)
        {
            const auto address = call.symbol_address(name);
            return address ? call.memory().read32(*address).value_or(0) : 0;
        }

        void dictionary(UserlandHleCall& call, Word key, Word value, Step next)
        {
            if (!key || !value || !call.write32(stack_ + 40, key) ||
                !call.write32(stack_ + 44, value))
                return cleanup(call);
            invoke(call, "_CFDictionaryCreate",
                { 0, stack_ + 40, stack_ + 44, 1,
                    call.symbol_address(key_callbacks).value_or(0),
                    call.symbol_address(value_callbacks).value_or(0) },
                next);
        }

        bool copy_plane(AddressSpace& memory, Word stride)
        {
            const auto width = session_->width;
            const auto height = session_->height >> plane_;
            if (!base_ || stride < width ||
                std::uint64_t(base_) + std::uint64_t(stride) * (height - 1) +
                        width >
                    (std::uint64_t { 1 } << 32))
                return false;
            auto pixels =
                std::as_writable_bytes(std::span { session_->pixels })
                    .subspan(plane_ * width * session_->height, width * height);
            if (stride == width)
                return memory.copy_out(base_, pixels);
            for (Word row = 0; row < height; ++row)
                if (!memory.copy_out(base_ + stride * row,
                        pixels.subspan(row * width, width)))
                    return false;
            return true;
        }

        void make_block(UserlandHleCall& call)
        {
            // AssureMemoryNow creates a contiguous guest-owned allocation.
            invoke(call, "_CMBlockBufferCreateWithMemoryBlock",
                { 0, 0, size_, 0, 0, 0, size_, 1, stack_ + 32 }, Step::Block);
        }

        void emit(UserlandHleCall& call)
        {
            invoke(call, "_VTEncoderSessionEmitEncodedFrame",
                { session_->session, frame_, 0, 0, sample_ }, Step::Emit);
        }

        std::uint64_t pts() const
        {
            return timing_[6] | (std::uint64_t(timing_[7]) << 32);
        }

        bool take_samples(UserlandHleCall& call, const CameraPreview& preview)
        {
            auto& session = *session_;
            const auto scale = session.timescale;
            if (timing_[8] != scale || pts() < session.start_pts ||
                !session.camera->matches(preview))
                return false;
            const auto elapsed = pts() - session.start_pts;
            const auto target = elapsed / scale * 30 +
                                ((elapsed % scale) * 30 + scale / 2) / scale +
                                1;
            const auto count = unsigned(std::clamp<std::uint64_t>(
                target > session.samples ? target - session.samples : 1, 1,
                120));
            auto frames = session.camera->take(count, force_keyframe_);
            if (frames.empty())
                return false;
            // The first guest buffer may already be several exposures old
            // when MediaCodec starts. Map sensor time to the guest epoch.
            // Preserve real gaps if the producer stalled or the queue filled.
            const auto stamp = frames.front().timestamp_ns;
            const auto delay =
                stamp > session.sensor_epoch ? stamp - session.sensor_epoch : 0;
            const auto slot = (delay * 30 + 500000000) / 1000000000;
            const auto first = std::max(session.samples, slot);
            next_sample_ = first + frames.size();
            const auto time = session.start_pts + (first * scale + 15) / 30;
            timing_[0] = 1;
            timing_[1] = timing_[4] = timing_[5] = 0;
            timing_[2] = 30;
            timing_[3] = 1;
            timing_[6] = timing_[12] = Word(time);
            timing_[7] = timing_[13] = Word(time >> 32);
            if (!call.memory().copy_in(stack_ + timing_offset,
                    std::as_bytes(std::span { timing_ })))
                return false;
            std::size_t total = 0;
            for (const auto& sample : frames) {
                total += sample.frame.sample.size();
                sizes_.push_back(Word(sample.frame.sample.size()));
                sync_.push_back(sample.frame.sync);
            }
            encoded_ = std::move(frames.front().frame);
            encoded_->sample.reserve(total);
            for (std::size_t i = 1; i < frames.size(); ++i) {
                const auto& bytes = frames[i].frame.sample;
                encoded_->sample.insert(
                    encoded_->sample.end(), bytes.begin(), bytes.end());
            }
            return true;
        }

        void mark_samples(UserlandHleCall& call)
        {
            while (index_ < sizes_.size()) {
                const auto i = index_++;
                if (sync_.empty() ? !encoded_->sync : !sync_[i])
                    return invoke(call, "_CFArrayGetValueAtIndex",
                        { attachments_, i }, Step::Dictionary);
            }
            emit(call);
        }

        void advance(UserlandHleCall& call, Step step)
        {
            const auto result = call.argument(0);
            const auto out = [&] {
                return call.memory().read32(stack_ + 32).value_or(0);
            };
            auto& session = *session_;
            switch (step) {
            case Step::KeyFrame:
                force_keyframe_ =
                    result && result == object(call, boolean_true);
                return invoke(
                    call, "_CVPixelBufferGetWidth", { buffer_ }, Step::Width);
            case Step::Width:
                if (result != session.width)
                    break;
                return invoke(
                    call, "_CVPixelBufferGetHeight", { buffer_ }, Step::Height);
            case Step::Height:
                if (result != session.height)
                    break;
                return invoke(call, "_CVPixelBufferGetPixelFormatType",
                    { buffer_ }, Step::Format);
            case Step::Format:
                if (result != format_420f && result != format_420v)
                    break;
                if (!session.codec && !session.camera) {
                    session.full_range = result == format_420f;
                    const auto factory = h264_encoder_factory();
                    if (!factory)
                        break;
                    session.codec = factory(
                        { session.width, session.height, session.full_range });
                    if (!session.codec)
                        break;
                }
                if (session.full_range != (result == format_420f))
                    break;
                return invoke(call, "_CVPixelBufferLockBaseAddress",
                    { buffer_, 1 }, Step::Lock);
            case Step::Lock:
                if (result)
                    break;
                return invoke(call, "_CVPixelBufferGetBaseAddressOfPlane",
                    { buffer_, plane_ }, Step::Base);
            case Step::Base:
                base_ = result;
                if (!plane_ && session.source &&
                    (session.camera || session.codec->pipelined())) {
                    auto preview =
                        session.source(base_, session.width, session.height);
                    const bool eligible =
                        preview && timing_[8] && !preview->rotation &&
                        !preview->mirror && preview->timestamp_ns &&
                        (preview->crop_width
                                ? preview->crop_width
                                : preview->width) == session.width &&
                        (preview->crop_height
                                ? preview->crop_height
                                : preview->height) == session.height;
                    if (eligible && !session.camera) {
                        session.start_pts = pts();
                        session.sensor_epoch = preview->timestamp_ns;
                        session.samples = 0;
                        session.timescale = timing_[8];
                        session.camera =
                            std::make_unique<CameraEncoder>(*preview,
                                VideoEncoderConfig { session.width,
                                    session.height, session.full_range },
                                std::move(session.codec));
                        session.pixels = { };
                    }
                    if (session.camera) {
                        if (eligible && take_samples(call, *preview)) {
                            copied_ = true;
                            return invoke(call,
                                "_CVPixelBufferUnlockBaseAddress",
                                { buffer_, 1 }, Step::Unlock);
                        }
                        // The stream changed or the worker timed out. The
                        // guest pixel buffer is still locked and authoritative.
                        session.camera.reset();
                        session.source = { };
                        force_keyframe_ = true;
                        if (session.description)
                            owned_.push_back(
                                std::exchange(session.description, 0));
                        const auto factory = h264_encoder_factory();
                        if (factory)
                            session.codec = factory({ session.width,
                                session.height, session.full_range });
                        if (!session.codec)
                            return invoke(call,
                                "_CVPixelBufferUnlockBaseAddress",
                                { buffer_, 1 }, Step::Unlock);
                    }
                }
                if (!plane_)
                    session.pixels.resize(
                        session.width * session.height * 3U / 2U);
                return invoke(call, "_CVPixelBufferGetBytesPerRowOfPlane",
                    { buffer_, plane_ }, Step::Stride);
            case Step::Stride:
                copied_ = copy_plane(call.memory(), result);
                if (copied_ && plane_++ == 0)
                    return invoke(call, "_CVPixelBufferGetBaseAddressOfPlane",
                        { buffer_, plane_ }, Step::Base);
                return invoke(call, "_CVPixelBufferUnlockBaseAddress",
                    { buffer_, 1 }, Step::Unlock);
            case Step::Unlock: {
                if (result || !copied_)
                    break;
                if (!encoded_) {
                    encoded_ =
                        session.codec->encode(session.pixels, force_keyframe_);
                    if (encoded_)
                        sizes_.push_back(
                            static_cast<Word>(encoded_->sample.size()));
                }
                if (!encoded_) {
                    // A timed-out access unit can still be queued in the
                    // codec. Never give it the next guest frame's timestamp.
                    session.codec.reset();
                    break;
                }
                size_ = static_cast<Word>(encoded_->sample.size());
                if (session.description)
                    return make_block(call);
                const auto& config = encoded_->configuration;
                if (config.size() > stack_size - config_offset ||
                    !call.memory().copy_in(stack_ + config_offset,
                        std::as_bytes(std::span { config })))
                    break;
                return invoke(call, "_CFDataCreate",
                    { 0, stack_ + config_offset,
                        static_cast<Word>(config.size()) },
                    Step::Config);
            }
            case Step::Config:
                if (!result)
                    break;
                owned_.push_back(result);
                return invoke(call, "_CFStringCreateWithCString",
                    { 0, call.intern_string("avcC"), 0x08000100 },
                    Step::AtomName);
            case Step::AtomName:
                if (!result)
                    break;
                owned_.push_back(result);
                return dictionary(
                    call, result, owned_[owned_.size() - 2], Step::Atoms);
            case Step::Atoms:
                if (!result)
                    break;
                owned_.push_back(result);
                return dictionary(
                    call, object(call, atoms_key), result, Step::Extensions);
            case Step::Extensions:
                if (!result)
                    break;
                owned_.push_back(result);
                return invoke(call,
                    "_VTEncoderSessionCreateVideoFormatDescription",
                    { session.session, avc1, session.width, session.height,
                        result, stack_ + 32 },
                    Step::Description);
            case Step::Description:
                if (result || !out())
                    break;
                session.description = out();
                return make_block(call);
            case Step::Block:
                if (result || !out())
                    break;
                block_ = out();
                owned_.push_back(block_);
                return invoke(call, "_CMBlockBufferGetDataPointer",
                    { block_, 0, 0, 0, stack_ + 32 }, Step::Data);
            case Step::Data:
                if (result || !out() ||
                    !call.memory().copy_in(
                        out(), std::as_bytes(std::span { encoded_->sample })) ||
                    !call.memory().copy_in(stack_ + config_offset,
                        std::as_bytes(std::span { sizes_ })))
                    break;
                return invoke(call, "_CMSampleBufferCreate",
                    { 0, block_, 1, 0, 0, session.description,
                        Word(sizes_.size()), 1, stack_ + timing_offset,
                        Word(sizes_.size()), stack_ + config_offset,
                        stack_ + 32 },
                    Step::Sample);
            case Step::Sample:
                if (result || !out())
                    break;
                sample_ = out();
                owned_.push_back(sample_);
                if (encoded_->sync && sizes_.size() == 1)
                    return emit(call);
                return invoke(call, "_CMSampleBufferGetSampleAttachmentsArray",
                    { sample_, 1 }, Step::Attachments);
            case Step::Attachments:
                if (!result)
                    break;
                attachments_ = result;
                return mark_samples(call);
            case Step::Dictionary: {
                const auto key = object(call, not_sync_key);
                const auto value = object(call, boolean_true);
                if (!result || !key || !value)
                    break;
                return invoke(call, "_CFDictionarySetValue",
                    { result, key, value }, Step::SetNotSync);
            }
            case Step::SetNotSync:
                return mark_samples(call);
            case Step::Emit:
                if (!result && next_sample_)
                    session.samples = next_sample_;
                status_ = result;
                break;
            case Step::Cleanup:
                return cleanup(call);
            }
            if (status_ && call.output().enabled("[video]"))
                call.output().line("[video] H.264 encode failed step=" +
                                   std::to_string(static_cast<int>(step)) +
                                   " result=" + std::to_string(result));
            cleanup(call);
        }

        std::shared_ptr<Session> session_;
        std::optional<EncodedVideoFrame> encoded_;
        std::vector<Word> owned_, sizes_;
        std::array<Word, 18> timing_ { };
        std::vector<bool> sync_;
        Word attachments_ { }, index_ { };
        std::uint64_t next_sample_ { };
        Word frame_ { }, buffer_ { }, stack_ { }, base_ { }, plane_ { };
        Word block_ { }, sample_ { }, size_ { }, status_ { failed };
        bool copied_ { }, force_keyframe_ { };
    };

    struct EncoderBridge {
        bool enabled { };
        std::map<Word, std::shared_ptr<Session>> sessions;

        bool available(UserlandHleCall& call, const EncoderPlugin& plugin)
        {
            const auto found = [&](const char* name) {
                return call.symbol_address(name).has_value();
            };
            constexpr std::array required { atoms_key, not_sync_key,
                key_callbacks, value_callbacks, boolean_true };
            enabled = found(plugin.start) && found(plugin.encode) &&
                      found(plugin.complete) &&
                      (found(plugin.finalize) ||
                          (&plugin == &h2 && found(fig_finalize))) &&
                      std::ranges::all_of(required, found) &&
                      std::ranges::all_of(core_video, found) &&
                      std::ranges::all_of(core_media, found) &&
                      std::ranges::all_of(core_foundation, found) &&
                      std::ranges::all_of(video_toolbox, found);
            return enabled;
        }
    };

    void install_plugin(UserlandHleRegistry& registry,
        const EncoderPlugin& plugin, CoreMediaHle::CameraSource source)
    {
        using Handler = UserlandHleRegistry::Handler;
        const auto add = [&](const char* symbol, Handler handler) {
            registry.register_function(plugin.image, symbol, std::move(handler),
                UserlandHleRegistry::SymbolLookup::ImageAndCacheLocals);
        };
        const auto bridge = std::make_shared<EncoderBridge>();
        const auto check = [bridge, &plugin](UserlandHleCall& call) {
            if (!bridge->available(call, plugin))
                return call.resume_original_persistently();
            call.set_return(0);
        };
        const auto create = [bridge, &plugin](UserlandHleCall& call) {
            // The original H2 plug-in registers unconditionally. Newer
            // versions additionally request a platform check before create.
            if (!bridge->available(call, plugin))
                return call.resume_original_persistently();
            const auto slot = call.argument(0);
            call.set_return(slot && call.write32(slot, 0) ? 0 : invalid);
        };
        const auto control = [bridge](UserlandHleCall& call) {
            // A host session has no hardware context or driver thread.
            if (!bridge->enabled || call.argument(0))
                return call.resume_original_persistently();
            call.set_return(0);
        };
        if (&plugin == &h2) {
            add("_H264VideoEncoderVA_CheckPlatform", check);
            add("__Z32H264VideoEncoderVA_CheckPlatformv", check);
            add("_H264VideoEncoderVA_DriverCreate", create);
            add("__Z31H264VideoEncoderVA_DriverCreatePP32H264VideoEncoderVA_"
                "DriverContext",
                create);
            add("_H264VideoEncoderVA_DriverDelete", control);
            add("__Z31H264VideoEncoderVA_DriverDeleteP32H264VideoEncoderVA_"
                "DriverContext",
                control);
            add("_H264VideoEncoderVA_DriverStop", control);
            add("__Z29H264VideoEncoderVA_DriverStopP32H264VideoEncoderVA_"
                "DriverContext",
                control);
            add("_H264VideoEncoderVA_SetInternalThreadPriority", control);
            add("__Z44H264VideoEncoderVA_"
                "SetInternalThreadPriorityP32H264VideoEncoderVA_DriverContextb",
                control);
        } else {
            add("_AppleVXE380VA_CheckPlatform", check);
            add("_AppleVXE380VA_DriverCreate", create);
            // Newer H4 plug-ins query the hardware generation during
            // construction and pre-initialize the device in StartSession.
            add("_AppleVXE380VA_GetDeviceType",
                [bridge](UserlandHleCall& call) {
                    if (!bridge->enabled || call.argument(0))
                        return call.resume_original_persistently();
                    call.set_return(0xf4); // VXE380 H4
                });
            add("_AppleVXE380VA_DriverPreInit", control);
            add("_AppleVXE380VA_DriverDelete", control);
            add("_AppleVXE380VA_DriverStop", control);
            add("_AppleVXE380VA_SetInternalThreadPriority", control);
            add("_AppleVXE380VA_SetNewPrioritySession", control);
        }

        add(plugin.start, [bridge, source](UserlandHleCall& call) {
            if (!bridge->enabled)
                return call.resume_original_persistently();
            const auto encoder = call.argument(0), session = call.argument(1);
            const auto width = call.argument(2), height = call.argument(3);
            const VideoEncoderConfig config { width, height, false };
            if (!encoder || !session || !config.valid() ||
                bridge->sessions.contains(encoder)) {
                call.set_return(invalid);
                return;
            }
            call.resume_original_persistently([=](UserlandHleCall& ready) {
                if (ready.argument(0))
                    return;
                auto state = std::make_shared<Session>();
                state->source = source;
                state->session = session;
                state->width = width;
                state->height = height;
                bridge->sessions.emplace(encoder, std::move(state));
                if (ready.output().enabled("[video]"))
                    ready.output().line("[video] H.264 encoder session " +
                                        std::to_string(width) + "x" +
                                        std::to_string(height));
            });
        });
        add(plugin.encode, [bridge](UserlandHleCall& call) {
            const auto found = bridge->sessions.find(call.argument(0));
            if (found == bridge->sessions.end())
                return call.resume_original_persistently();
            std::make_shared<EncodeFrame>(found->second)->start(call);
        });
        add(plugin.complete, [bridge](UserlandHleCall& call) {
            if (!bridge->sessions.contains(call.argument(0)))
                return call.resume_original_persistently();
            // The encoder has no delayed frames. Delivery finishes before the
            // corresponding EncodeFrame call returns to VideoToolbox.
            call.set_return(0);
        });
        const auto finalize = [bridge](UserlandHleCall& call) {
            auto found = bridge->sessions.extract(call.argument(0));
            if (!found || !found.mapped()->description)
                return call.resume_original_persistently();
            const auto description = found.mapped()->description;
            call.resume_original_persistently(
                [description](UserlandHleCall& ready) {
                    ready.cpu().registers()[0] = description;
                    static_cast<void>(ready.call_guest_function(
                        "_CFRelease", [](UserlandHleCall&) { }));
                });
        };
        add(plugin.finalize, finalize);
        if (&plugin == &h2)
            add(fig_finalize, finalize);
    }
} // namespace

void register_h264_encoder_hle(
    UserlandHleRegistry& registry, CoreMediaHle::CameraSource source)
{
    if (!h264_encoder_factory())
        return;
    constexpr auto cf = "/CoreFoundation.framework/CoreFoundation";
    constexpr auto cm = "/CoreMedia.framework/CoreMedia";
    for (auto name : core_foundation)
        registry.register_guest_function(cf, name);
    for (auto name : core_video)
        registry.register_guest_function(
            "/CoreVideo.framework/CoreVideo", name);
    for (auto name : core_media)
        registry.register_guest_function(cm, name);
    for (auto name : video_toolbox)
        registry.register_guest_function(
            "/VideoToolbox.framework/VideoToolbox", name);
    for (auto name : { key_callbacks, value_callbacks, boolean_true })
        registry.register_guest_data_symbol(cf, name);
    registry.register_guest_data_symbol(
        "/VideoToolbox.framework/VideoToolbox", force_key);
    for (auto name : { atoms_key, not_sync_key })
        registry.register_guest_data_symbol(cm, name);

    install_plugin(registry, h2, source);
    install_plugin(registry, h4, std::move(source));
}
} // namespace ilemu
