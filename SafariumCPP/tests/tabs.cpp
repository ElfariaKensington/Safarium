#include "browser_toolbar.hpp"
#include <cmath>
#include <iostream>

int main() {
    using namespace lg;
    BrowserToolbar bar;
    bar.canGoBack = false;
    int failures = 0;
    auto check = [&](bool good, const char* what) {
        if (!good) { ++failures; std::cerr << what << '\n'; }
    };
    // SafariMetricsTests and CompactTabAddressBarTests in SafariShell.
    for (auto [width, expected] : std::vector<std::pair<int,int>>{
             {834,280}, {1000,280}, {1200,290}, {1440,348}, {1600,387}}) {
        bar.layout(width, 800);
        check(bar.tabRect(0).w == expected, "Natural compact width");
        check(std::abs(bar.tabRect(0).center().x - width / 2.f) <= 1, "Pane centering");
    }
    bar.layout(1200, 800);
    bar.focusAddress();
    bar.layout(1200, 800);
    check(bar.tabRect(0).w == 290, "Focus preserves track");
    bar.newTab();
    check(bar.tabRect(1).w == 290 && bar.tabRect(1).x == bar.tabRect(0).right() + 1, "Two regular slots");
    bar.sidebarVisible = true;
    bar.sidebarInset = 240;
    bar.layout(1200, 800);
    check(bar.tabRect(0).w == 280 && std::abs(bar.tabRect(0).x + 280.5f - 720) <= 1, "Open sidebar");
    check(bar.sidebarGroup().buttons[0].symbol == "sf:plus.square.on.square", "Sidebar new tab control");
    bar.tabs[0].pinned = true;
    bar.layout(1200, 800);
    check(bar.tabRect(0).w == 36 && bar.tabRect(1).x == bar.tabRect(0).right() + 4, "Pin spacing");
    bar.tabs[0].pinned = false;
    bar.sidebarVisible = false;
    bar.select(0);
    for (int count : {3, 4, 5, 10, 18, 30}) {
        bar.tabs.resize(count);
        bar.layout(1200, 800);
        const auto last = bar.tabRect(count - 1);
        const float span = last.right() - bar.tabRect(0).x;
        check(last.w > 0 && last.right() < bar.actionGroup().frame.x, "Last tab fits");
        // Three slots share the available space. In a crowded track the active
        // reservation yields to preserve at least 24 pt per inactive slot.
        float expected = count == 3 ? std::floor((span - 2) / 3) : count == 30 ? span - 29 * 25 : 280;
        check(bar.tabRect(0).w == expected, "Active reservation");
        for (int i = 1; i < count; ++i)
            check(bar.tabRect(i).x == bar.tabRect(i-1).right() + 1, "No overlap or missing divider");
    }
    // The source tests also cover a 797 pt track with ten tabs.
    bar.tabs.resize(10);
    bar.layout(1130, 800);
    check(bar.tabRect(9).right() - bar.tabRect(0).x == 797, "Constrained track");
    check(bar.tabRect(0).w == 265 && bar.tabRect(9).w == 58, "Ten tabs at 797 pt");
    bar.tabs.resize(3);
    bar.layout(1200, 800);
    std::vector<int> order;
    bar.onReorder = [&](const auto& indices) { order = indices; };
    bar.moveTab(0, 2);
    check(order == std::vector<int>{1,2,0} && bar.selected == 2, "Duplicate URLs retain identity");
    return failures != 0;
}
