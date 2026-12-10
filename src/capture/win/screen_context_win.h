#pragma once

#include "common/types.h"
#include <windows.h>

namespace hoverdict {

uint32_t queryMonitorDpi(HMONITOR hMon);
uint32_t queryMonitorDpiAtPoint(int x, int y);
bool detectFullscreenOnMonitor(HMONITOR targetMon, const RECT& monRect);
void captureScreenContextAtCursor(int cursorX,
                                  int cursorY,
                                  const RectI& monitorRect,
                                  bool isFullscreenApp,
                                  ScreenContext& outCtx,
                                  uintptr_t* outRootHwnd = nullptr);

} // namespace hoverdict
