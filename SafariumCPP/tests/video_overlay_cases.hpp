#pragma once

#include "video_overlay.hpp"
#include <cmath>
#include <limits>
#include <stdexcept>

inline void runVideoOverlayTests() {
    using namespace safarium;
    using namespace lg;
    auto check = [](bool good, const char* message) { if (!good) throw std::runtime_error(message); };
    auto near = [](double a, double b) { return std::abs(a - b) < .001; };
    const Rect rect{10, 20, 320, 180};
    auto state = VideoState::parse(R"({"cur":12.5,"dur":300,"paused":false,"muted":true,"vol":0.4,"radius":8,"clipTop":3,"clipBottom":5})");
    check(state && near(state->currentTime, 12.5) && near(state->duration, 300) && !state->paused && state->muted &&
          near(state->volume, .4) && near(state->cornerRadius, 8) && near(state->clipTop, 3) && near(state->clipBottom, 5), "Parse complete Swift video telemetry state");
    state = VideoState::parse("{}");
    check(state && state->paused && !state->muted && state->volume == 1 && state->currentTime == 0 && state->duration == 0,
          "Omitted JSON fields use Swift defaults");
    state = VideoState::parse(R"({"cur":"9","paused":"yes","muted":"yes","vol":null})");
    check(state && state->currentTime == 0 && state->paused && !state->muted && state->volume == 1,
          "Wrong JSON field types use defaults");
    state = VideoState::parse(R"({"cur":4,"dur":60,"vol":1,"radius":-4,"clipTop":-1})");
    check(state && state->currentTime == 4 && state->duration == 60 && state->cornerRadius == -4 && state->clipTop == -1,
          "Integer and negative geometry values pass through model parsing");
    check(!VideoState::parse("") && !VideoState::parse("{not json") && !VideoState::parse("[1,2,3]") && !VideoState::parse("\"x\""),
          "Malformed and non-object JSON rejected");
    check(formatVideoTime(0) == "0:00" && formatVideoTime(5) == "0:05" && formatVideoTime(65) == "1:05" &&
          formatVideoTime(3599) == "59:59" && formatVideoTime(3600) == "1:00:00" && formatVideoTime(3661) == "1:01:01" &&
          formatVideoTime(59.99) == "0:59" && formatVideoTime(-5) == "0:00" &&
          formatVideoTime(std::numeric_limits<double>::quiet_NaN()) == "0:00" && formatVideoTime(std::numeric_limits<double>::infinity()) == "0:00",
          "Source time formatter truncates fractions and hides invalid durations");

    VideoOverlay overlay;
    overlay.setViewport({0, 0, 800, 600});
    const char* paused = R"({"cur":40,"dur":120,"paused":true,"vol":0.8})";
    overlay.updateVideo("t1", "", paused, rect, true);
    check(overlay.videoCount() == 0, "Empty video ID ignored");
    overlay.updateVideo("t1", "v1", paused, rect, true);
    overlay.updateVideo("t1", "v2", paused, rect, true);
    check(overlay.videoCount() == 2 && overlay.visibleCount() == 0, "One HUD per video, hidden until tab becomes active");
    overlay.setActiveTab("t1");
    check(overlay.visibleCount() == 2, "Active tab reveals its visible HUDs");
    const Rect newRect{0,0,400,225};
    overlay.updateVideo("t1", "v1", paused, newRect, true);
    check(overlay.videoCount() == 2 && overlay.videoFrame("t1", "v1")->w == 400, "Repeated update reuses HUD frame");
    overlay.updateVideo("t2", "v9", paused, rect, true);
    overlay.setActiveTab("t2");
    check(overlay.visibleCount() == 1 && overlay.videoVisible("t2", "v9") && !overlay.videoVisible("t1", "v1"), "Switching tabs hides inactive HUDs");
    overlay.updateVideo("t2", "v9", paused, rect, false);
    check(overlay.visibleCount() == 0 && overlay.videoCount() == 3, "Invisible update hides without destroying HUD");
    overlay.updateVideo("t2", "v9", "", rect, true);
    check(overlay.videoCount() == 2, "Empty state tears down known HUD");
    overlay.updateVideo("t2", "ghost", "", rect, false);
    overlay.clearTab("unknown");
    check(overlay.videoCount() == 2, "Unknown removal harmless");
    overlay.clearTab("t1");
    check(overlay.videoCount() == 0, "Clearing tab destroys only its HUDs");

    const auto rest = VideoHudLayout::compute(rect, true);
    const auto controls = VideoHudLayout::compute(rect, false);
    check(near(rest.play.center().x, rect.center().x) && near(rest.play.center().y, rect.center().y) && !rest.showFullscreen && !rest.showTimes,
          "Small paused video resting play button is centered, other optional controls gated");
    check(controls.play.center().y < rest.play.center().y && near(controls.hide.x, 19) && near(controls.pill.h, 25), "Source HUD dimensions and non-resting center shift");
    auto wide = VideoHudLayout::compute({0,0,640,360}, false);
    check(wide.showFullscreen && wide.showTimes && wide.volumePopover.bottom() < wide.pill.y && near(wide.volumePopover.w, 34), "Wide HUD reveals times/fullscreen and upward slider geometry");

    overlay.setActiveTab("t1");
    overlay.updateVideo("t1", "v1", paused, rect, true);
    overlay.tick(.25f);
    std::string command;
    std::optional<double> parameter;
    int commands = 0;
    overlay.onVideoCommand = [&](const auto& tab, const auto& video, const auto& cmd, auto val) {
        check(tab == "t1" && video == "v1", "Command routed to the active tab/video identity");
        command = cmd; parameter = val; ++commands;
    };
    auto pointer = [&](InputEvent::Type type, Vec2 point, int clicks = 1) {
        auto e = InputEvent::signal(type); e.x = point.x; e.y = point.y; e.clickCount = clicks;
        return overlay.input(e);
    };
    auto click = [&](Vec2 point) {
        check(pointer(InputEvent::MouseDown, point), "Video HUD captures pointer down");
        check(pointer(InputEvent::MouseUp, point), "Video HUD consumes pointer release");
    };
    pointer(InputEvent::MouseMove, rect.center());
    overlay.tick(.25f);
    click(controls.play.center());
    check(command == "togglePlay" && !parameter, "Play button emits native video command");
    click(controls.back10.center());
    check(command == "seekBy" && parameter && *parameter == -10, "Back ten seconds emits signed relative seek");
    click(controls.forward10.center());
    check(command == "seekBy" && parameter && *parameter == 10, "Forward ten seconds emits signed relative seek");
    click(controls.scrubTrack.center());
    check(command == "seekTo" && parameter && near(*parameter, .5), "Scrubber emits normalized seek fraction");
    pointer(InputEvent::MouseMove, controls.volumeButton.center());
    overlay.tick(.2f);
    click({controls.volumeTrack.center().x, controls.volumeTrack.y});
    check(command == "setVolume" && parameter && near(*parameter, 1), "Upward volume slider maps its top to full volume");
    click(controls.volumeButton.center());
    check(command == "toggleMute" && !parameter, "Volume icon toggles mute");
    check(!pointer(InputEvent::Scroll, rect.center()), "Video wheel passes through to page");
    check(pointer(InputEvent::MouseDown, {rect.x + 12, rect.center().y}, 2) && command == "fullscreen",
          "Double click on empty video canvas requests fullscreen");

    ElementContext context;
    context.vpW = 800; context.vpH = 600;
    DrawList out;
    const auto emptyCanvas = Vec2{rect.x + 12, rect.center().y};
    click(emptyCanvas);
    overlay.tick(.3f);
    overlay.draw(context, out);
    check(out.glassOverlay.empty(), "Manual hide hides all glass including on a paused video");
    click(emptyCanvas);
    overlay.tick(.3f);
    overlay.draw(context, out);
    check(!out.glassOverlay.empty(), "Clicking hidden canvas reveals controls");
    overlay.updateVideo("t1", "v1", R"({"cur":41,"dur":120,"paused":false})", rect, true);
    pointer(InputEvent::MouseMove, emptyCanvas);
    overlay.tick(2.1f); overlay.tick(.25f);
    out.clear(); overlay.draw(context, out);
    check(out.glassOverlay.empty(), "Playing HUD auto-hides after two seconds away from controls");
    pointer(InputEvent::MouseMove, emptyCanvas);
    overlay.tick(.25f);
    out.clear(); overlay.draw(context, out);
    check(!out.glassOverlay.empty(), "Mouse movement restores playing HUD");
    const int beforeRemoval = commands;
    overlay.updateVideo("t1", "v1", "", rect, false);
    check(!pointer(InputEvent::MouseDown, rect.center()) && commands == beforeRemoval, "Torn-down HUD cannot intercept input or dispatch commands");
}
