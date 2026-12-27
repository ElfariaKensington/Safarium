#pragma once
#include <cstdint>

using SafariumScrollToY = void (*)(void*, uint64_t, double);

extern "C" bool SafariumIsSmoothedWheel();
extern "C" void SafariumWheelPoints(float* x, float* y);
extern "C" void SafariumUpdateWebScroller(void* owner, intptr_t windowNumber, uint64_t tabID,
    double right, double top, double bottom, double scrollY, double contentHeight, double viewportHeight,
    double topInset, double pageScale, double overscroll, bool dark, bool eligible, SafariumScrollToY scrollToY);
extern "C" void SafariumRemoveWebScroller(void* owner);
