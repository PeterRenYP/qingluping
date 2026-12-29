#pragma once
#include "recorder.h"

namespace ui {
using rec::Resolution;
using rec::wstring;
wstring pixels(Resolution size);
wstring resolutionLabel(Resolution size);
std::optional<Resolution> pickResolution(HWND owner,HWND button,Resolution current,
                                        Resolution output,Resolution limit,bool recording);
}
