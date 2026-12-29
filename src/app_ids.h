#pragma once

namespace ui {
// 主界面与交互回归共用控件编号，避免测试依赖界面文案或屏幕坐标。
enum Id {
    Window=100, Display, SourcePicker,
    Daily, Lesson, Game, Custom, Fps, Rate,
    Test=110, Off, All, Process, ProgramPicker, Mic, MicPicker, Folder, Open, Toggle, OutputSize, AutoRate,
    Interval, AutoMerge, HideRecorder
};
}
