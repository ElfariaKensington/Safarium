#pragma once
#include <string_view>

namespace safarium::youtube {

inline bool rememberTheaterMode(std::string_view url, bool privateMode) {
    return !privateMode && (url.starts_with("https://www.youtube.com/") ||
                            url.starts_with("https://youtube.com/"));
}

// Keep YouTube's own preference in the current site's cookie jar. Re-read on
// change so a later toggle or deletion wins, even with several open watch tabs.
inline constexpr char theaterModeScript[] = R"JS((() => {
    if (window !== top || !window.cookieStore) return;
    const remember = async () => {
        try {
            const wide = await cookieStore.get('wide');
            if (!wide || wide.path !== '/' || wide.expires != null ||
                (wide.value !== '1' && wide.value !== '0')) return;
            await cookieStore.set({...wide, expires: Date.now() + 365 * 86400000});
        } catch {
            // Site data may be blocked or the document may have navigated.
        }
    };
    cookieStore.addEventListener('change', event => {
        if (event.changed.some(cookie => cookie.name === 'wide')) remember();
    });
    remember();
})())JS";

} // namespace safarium::youtube
