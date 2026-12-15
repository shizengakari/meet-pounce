#pragma once

#include <functional>
#include <string_view>

namespace mp {

/// タスクトレイと電源・表示イベントのコマンド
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

/// トレイアイコンのツールチップを更新
void update_tray_tooltip(std::string_view tip_text);

/// トレイを作成してメッセージループを実行
int run_tray_loop(std::function<void(TrayCommand)> on_command);

} // namespace mp
