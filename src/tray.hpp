#pragma once

#include <functional>
#include <string_view>

namespace mp {

/// タスクトレイおよび OS 電源イベントからのコマンド
enum class TrayCommand {
    OpenSettings,
    SyncNow,
    TestToast,
    PowerResume,
    PowerModeChanged,
    Quit,
};

/// 既定のブラウザで URL を開く
void open_browser(std::string_view url);

/// タスクトレイアイコンのツールチップを更新する（重複更新はスキップ）
void update_tray_tooltip(std::string_view tip_text);

/// メインスレッドでタスクトレイを作成し、終了までメッセージループを実行する
int run_tray_loop(std::function<void(TrayCommand)> on_command);

} // namespace mp
