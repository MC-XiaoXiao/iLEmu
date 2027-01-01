// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <cstdint>
#include <string_view>

namespace ilemu::offline_radio {
// A logical, ready SIM avoids the missing-SIM prompt. The modem is still
// unregistered. Both ABIs return the firmware's own CF objects.
inline constexpr std::string_view sim_ready { "_kCTSIMSupportSIMStatusReady" };
inline constexpr std::string_view not_registered {
    "_kCTRegistrationStatusNotRegistered"
};
inline constexpr std::string_view selection_disabled {
    "_kCTRegistrationNetworkSelectionModeDisabled"
};
inline constexpr std::string_view technology_unknown {
    "_kCTRegistrationRadioAccessTechnologyUnknown"
};

// These string queries can complete successfully without a value.
inline constexpr const char* empty_strings[] {
    "__CTServerConnectionCopyFirmwareVersion",
    "__CTServerConnectionCopySIMIdentity",
    "__CTServerConnectionCopyMobileIdentity",
    "__CTServerConnectionGetMobileSubscriberCountryCode",
    "__CTServerConnectionCopyOperatorName",
    "__CTServerConnectionCopyProviderName",
};

// The modem cannot become ready. ENODEV in CoreTelephony's POSIX domain
// lets clients handle missing hardware without repeatedly waiting on EAGAIN.
inline constexpr std::uint32_t equipment_info_unavailable_error { 19U };
inline constexpr const char* unavailable_objects[] {
    "__CTServerConnectionCopyMobileEquipmentInfo",
    "__CTServerConnectionCopyMobileSubscriberIdentity",
    "__CTServerConnectionCopyBootloaderVersion",
    "__CTServerConnectionCopyAudioVocoderInfo",
    "__CTServerConnectionGetCarrierEntitlements",
    "__CTServerConnectionCopyGid1",
    "__CTServerConnectionCopyGid2",
};
} // namespace ilemu::offline_radio
