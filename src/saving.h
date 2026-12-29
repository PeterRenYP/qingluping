#pragma once
#define IDD_SEGMENT_TIME 220
#define IDC_MINUTES 221
#define IDC_RANGE_HINT 222
#ifndef RC_INVOKED
#include "recorder.h"
namespace ui {
inline constexpr wchar_t preferenceKey[]=L"Software\\LightRecorder";
void loadSaving(rec::Options& cfg);
bool storeSaving(const rec::Options& cfg);
bool loadHideRecorder();
bool storeHideRecorder(bool hide);
std::optional<int> chooseInterval(HWND owner,HWND button,int currentSeconds);
}
#endif
