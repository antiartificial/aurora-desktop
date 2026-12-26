#pragma once

#include <chrono>

namespace aurora::ui::timing {

// Runtime timing policy for file watching, interactive motion, and UI feedback.
// Keep numeric duration literals here so the call sites say what the delay means.
inline constexpr auto kThumbnailRetry = std::chrono::seconds(3); // duration-literal-ok: policy value
inline constexpr auto kFileProgressRefresh = std::chrono::milliseconds(120); // duration-literal-ok: policy value
inline constexpr auto kAppActionCacheMiss = std::chrono::seconds(5); // duration-literal-ok: policy value
inline constexpr auto kAppActionCacheSuccess = std::chrono::seconds(30); // duration-literal-ok: policy value
inline constexpr auto kAppActionCacheFailure = std::chrono::seconds(2); // duration-literal-ok: policy value

inline constexpr auto kDirectoryWorkerStopWait = std::chrono::milliseconds(50); // duration-literal-ok: policy value
inline constexpr auto kDirectorySettleQuiet = std::chrono::milliseconds(90); // duration-literal-ok: policy value
inline constexpr auto kDirectorySettleMaximum = std::chrono::milliseconds(180); // duration-literal-ok: policy value
inline constexpr auto kDirectorySignaturePoll = std::chrono::milliseconds(75); // duration-literal-ok: policy value
inline constexpr auto kSmallDirectoryFingerprint = std::chrono::milliseconds(500); // duration-literal-ok: policy value
inline constexpr auto kLargeDirectoryFingerprint = std::chrono::seconds(2); // duration-literal-ok: policy value
inline constexpr auto kPlacesWorkerWait = std::chrono::seconds(2); // duration-literal-ok: policy value

inline constexpr auto kSpringOpenDelay = std::chrono::milliseconds(600); // duration-literal-ok: policy value
inline constexpr auto kGallerySpringOpenDelay = std::chrono::milliseconds(550); // duration-literal-ok: policy value
inline constexpr auto kTreeRevealStagger = std::chrono::milliseconds(18); // duration-literal-ok: policy value
inline constexpr auto kTooltipDelay = std::chrono::milliseconds(500); // duration-literal-ok: policy value

} // namespace aurora::ui::timing
