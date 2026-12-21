#pragma once

namespace arcana {

/// Running firmware version. Bumped by release-please (release-please-config.json
/// extra-files); OTA refuses any signed image whose version is not greater than this.
constexpr const char kFirmwareVersionString[] = "1.2.11"; // x-release-please-version

} // namespace arcana
