#pragma once

#include <functional>
#include <string_view>

namespace mp {

// タスクトレイと電源・表示イベントのコマンド
enum class TrayCommand {
    OpenSettings,
    SyncNow,
    TestToast,
    PowerResume,
    PowerModeChanged,
    DisplayOn,
    DisplayOff,
    Quit,
};

// トレイツールチップの更新とメッセージループ実行
void update_tray_tooltip(std::string_view tip_text);
int run_tray_loop(std::function<void(TrayCommand)> on_command);

} // namespace mp
