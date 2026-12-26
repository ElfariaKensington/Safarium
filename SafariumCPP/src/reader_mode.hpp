#pragma once

#include <string>

namespace safarium {

// Returns true for URLs that can host a readable web document (http/https with a host).
bool readerEligibleUrl(const std::string& url);

// Strips any #fragment suffix so in-page anchor jumps do not discard reader state.
std::string readerDocumentUrlKey(const std::string& url);

// JavaScript IIFE returning a boolean indicating whether the current DOM has a readable article.
std::string readerAvailabilityScript();

// JavaScript IIFE that mounts or re-opens the Reader sheet with Safari's slide-up enter animation.
// initialTheme may be empty (follow darkMode) or one of: white, sepia, gray, black.
// initialFont may be one of: athelas, charter, georgia, iowan, newyork, palatino, sf, seravek, times.
std::string readerEnterScript(const std::string& fontInstallScript, bool darkMode, bool reducedMotion,
                              const std::string& initialTheme = {}, const std::string& initialFont = "sf");

// JavaScript IIFE that plays Safari's slide-down exit animation and cleans up the Reader overlay.
std::string readerExitScript(bool reducedMotion);

// JavaScript IIFE that updates an active Reader sheet's theme live.
std::string readerSetThemeScript(const std::string& themeId);

// JavaScript IIFE that updates an active Reader sheet's font live.
std::string readerSetFontScript(const std::string& fontId);

// JavaScript IIFE that syncs an active Reader overlay when the app switches light/dark appearance.
std::string readerDarkModeSyncScript(bool darkMode);

} // namespace safarium
