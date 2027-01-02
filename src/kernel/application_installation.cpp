/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "device_state/application_installation.hpp"
#include "foundation/cpu.hpp"
#include "foundation/output.hpp"
#include "kernel/kernel.hpp"

#include <array>

namespace ilemu {
namespace {
    using Completion = std::function<void(bool)>;

    // iOS 7 accepts a bare URL without publishing a change to its observers.
    // Ask LSApplicationWorkspace to register the User record we just committed.
    // The firmware reads its own map. No archive-supplied paths or entitlements
    // are passed to LaunchServices, and no extra files are needed in the guest.
    class WorkspaceRegistration final
        : public std::enable_shared_from_this<WorkspaceRegistration> {
        using Call = UserlandHleCall;
        using Word = std::uint32_t;

    public:
        WorkspaceRegistration(Word identifier, Completion complete)
            : identifier_ { identifier }
            , complete_ { std::move(complete) }
        {
        }

        bool start(UserlandHleRegistry& registry)
        {
            return registry.queue_guest_function(
                "_objc_getClass", 0,
                [](Call& c) {
                    c.cpu().registers()[0] = c.intern_string("NSString");
                },
                [self = shared_from_this()](
                    Call& c) { self->next(c, StringClass); });
        }

    private:
        enum Step {
            StringClass,
            MakeString,
            MapPath,
            UserKey,
            Identifier,
            DictionaryClass,
            ReadFile,
            Map,
            ObjectForKey,
            Users,
            Record,
            WorkspaceClass,
            DefaultWorkspace,
            Workspace,
            Register,
            Registered
        };
        Word identifier_;
        Completion complete_;
        std::array<Word, Registered + 1> result_ { };

        void next(Call& call, Step step)
        {
            const auto value = call.argument(0);
            if (!value || step == Registered)
                return complete_(value != 0);
            result_[step] = value;
            const auto invoke = [&](Step target, std::string_view function,
                                    Word a, Word b = 0, Word c = 0) {
                if (!call.continue_deferred_guest_function(
                        function,
                        [a, b, c](Call& next) {
                            auto& r = next.cpu().registers();
                            r[0] = a;
                            r[1] = b;
                            r[2] = c;
                        },
                        [self = shared_from_this(), target](
                            Call& next) { self->next(next, target); }))
                    complete_(false);
            };
            const auto selector = [&](Step target, const char* name) {
                invoke(target, "_sel_registerName", call.intern_string(name));
            };
            const auto send = [&](Step target, Step receiver, Step method,
                                  Word argument = 0) {
                invoke(target, "_objc_msgSend", result_[receiver],
                    result_[method], argument);
            };

            switch (step) {
            case StringClass:
                return selector(MakeString, "stringWithUTF8String:");
            case MakeString:
                return send(MapPath, StringClass, MakeString,
                    call.intern_string("/var/mobile/Library/Caches/"
                                       "com.apple.mobile.installation.plist"));
            case MapPath:
                return send(UserKey, StringClass, MakeString,
                    call.intern_string("User"));
            case UserKey:
                return send(Identifier, StringClass, MakeString, identifier_);
            case Identifier:
                return invoke(DictionaryClass, "_objc_getClass",
                    call.intern_string("NSDictionary"));
            case DictionaryClass:
                return selector(ReadFile, "dictionaryWithContentsOfFile:");
            case ReadFile:
                return send(Map, DictionaryClass, ReadFile, result_[MapPath]);
            case Map:
                return selector(ObjectForKey, "objectForKey:");
            case ObjectForKey:
                return send(Users, Map, ObjectForKey, result_[UserKey]);
            case Users:
                return send(Record, Users, ObjectForKey, result_[Identifier]);
            case Record:
                return invoke(WorkspaceClass, "_objc_getClass",
                    call.intern_string("LSApplicationWorkspace"));
            case WorkspaceClass:
                return selector(DefaultWorkspace, "defaultWorkspace");
            case DefaultWorkspace:
                return send(Workspace, WorkspaceClass, DefaultWorkspace);
            case Workspace:
                return selector(Register, "registerApplicationDictionary:");
            case Register:
                return send(Registered, Workspace, Register, result_[Record]);
            case Registered:
                break;
            }
        }
    };

    void installed_notification(UserlandHleCall& call)
    {
        call.cpu().registers()[0] =
            call.intern_string("com.apple.mobile.application_installed");
    }

    bool reload_installation_map(
        UserlandHleRegistry& registry, Completion complete)
    {
        const auto yes = registry.symbol_address("_kCFBooleanTrue");
        const auto no = registry.symbol_address("_kCFBooleanFalse");
        const auto notified = [complete](UserlandHleCall& call) {
            complete(call.argument(0) == 0);
        };
        // The old installd caches its map across lookups. Have it rescan just
        // the user domain before SpringBoard asks for the updated list.
        if (yes && no &&
            registry.symbol_address("__MobileInstallationRebuildMap")) {
            return registry.queue_guest_function(
                "__MobileInstallationRebuildMap", 0,
                [yes, no](UserlandHleCall& call) {
                    auto& r = call.cpu().registers();
                    r[0] = r[1] = call.memory().read32(*no).value_or(0);
                    r[2] = call.memory().read32(*yes).value_or(0);
                },
                [complete, notified](UserlandHleCall& call) {
                    if (call.argument(0) != 0 ||
                        !call.continue_deferred_guest_function(
                            "_notify_post", installed_notification, notified))
                        complete(false);
                });
        }
        return registry.queue_guest_function(
            "_notify_post", 0, installed_notification, notified);
    }
} // namespace

bool CompatibilityKernel::can_register_application() const
{
    if (process_.exited ||
        process_image_ !=
            "/System/Library/CoreServices/SpringBoard.app/SpringBoard")
        return false;
    if (shared_state_->darwin_version == DarwinGeneration::Ios7)
        return userland_hle_.symbol_address("_objc_getClass") &&
               userland_hle_.symbol_address("_sel_registerName") &&
               userland_hle_.symbol_address("_objc_msgSend");
    if (shared_state_->darwin_version == DarwinGeneration::Ios6)
        return userland_hle_.symbol_address("_LSRegisterURL") &&
               userland_hle_.symbol_address(
                   "_CFURLCreateFromFileSystemRepresentation") &&
               userland_hle_.symbol_address("_CFRelease");
    return userland_hle_.symbol_address("_notify_post").has_value();
}

bool CompatibilityKernel::register_installed_application(
    const InstalledApplication& app, std::function<void(bool)> complete)
{
    const bool needs_record =
        shared_state_->darwin_version == DarwinGeneration::Ios7;
    if (shared_state_->darwin_version < DarwinGeneration::Ios6) {
        if (!userland_hle_.symbol_address("_LSRegisterURL"))
            return reload_installation_map(userland_hle_, std::move(complete));
        // iOS 5 needs the LaunchServices entry for icon lookup, but even a
        // successful LSRegisterURL does not refresh SpringBoard's app list.
        complete = [this, done = std::move(complete)](bool) {
            if (!reload_installation_map(userland_hle_, done))
                done(false);
        };
    }

    // The registry's intern table has one page for constant names. Keep
    // per-install arguments out of it, including long UTF-8 bundle names.
    const auto& value = needs_record ? app.identifier : app.path;
    const auto bytes =
        std::as_bytes(std::span { value.c_str(), value.size() + 1 });
    const auto argument = userland_hle_.allocate_data(bytes.size(), 1);
    if (!argument || !memory_.copy_in(argument, bytes))
        return false;
    if (needs_record)
        return std::make_shared<WorkspaceRegistration>(
            argument, std::move(complete))
            ->start(userland_hle_);

    // Run at a main-thread receive boundary. LaunchServices owns the live
    // database and sends the application-change event to SpringBoard.
    return userland_hle_.queue_guest_function(
        "_CFURLCreateFromFileSystemRepresentation", 0,
        [argument, size = value.size()](UserlandHleCall& call) {
            auto& r = call.cpu().registers();
            r[0] = 0;
            r[1] = argument;
            r[2] = static_cast<std::uint32_t>(size);
            r[3] = 1;
        },
        [complete](UserlandHleCall& call) {
            const auto url = call.argument(0);
            const auto setup = [url](UserlandHleCall& next) {
                next.cpu().registers()[0] = url;
                next.cpu().registers()[1] = 1; // Update existing registrations.
            };
            const auto registered = [complete, url](UserlandHleCall& next) {
                const auto status = static_cast<std::int32_t>(next.argument(0));
                if (status)
                    next.output().marker("[install] LSRegisterURL returned " +
                                         std::to_string(status));
                complete(status == 0);
                (void)next.continue_deferred_guest_function(
                    "_CFRelease", [url](UserlandHleCall& last) {
                        last.cpu().registers()[0] = url;
                    });
            };
            if (!url || !call.continue_deferred_guest_function(
                            "_LSRegisterURL", setup, registered))
                complete(false);
        });
}
} // namespace ilemu
