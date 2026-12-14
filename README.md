# meet-pounce

[![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C.svg)](https://isocpp.org/)
[![Platform](https://img.shields.io/badge/platform-Windows-0078d7.svg)]()
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

Google カレンダーからオンライン会議や予定を検出し、開始直前に Windows ネイティブ通知を出す常駐ツールです。通知からそのまま会議に参加できます。

## 使い方

`meet-pounce.exe` を起動します。初回はブラウザで設定画面が開きます。

1. Google Cloud の OAuth Client ID と Client Secret を入力
2. 「Google アカウントを追加」からカレンダーを連携
3. 通知タイミングやサウンドを設定して保存

保存後はタスクトレイに常駐します。

### オプション

```powershell
# 設定画面を開く
meet-pounce.exe --settings

# 通知テスト
meet-pounce.exe --test
```

## ビルド

Visual Studio（MSVC + Windows SDK）が必要です。

```powershell
# リリースビルド（build\meet-pounce.exe）
.\build.ps1

# テスト込みでビルド
.\build.ps1 -Test
```

## モジュール構成

| ファイル | 役割 |
| :--- | :--- |
| `src/main.cpp` | 起動処理と同期・通知スケジューラ |
| `src/tray.*` | タスクトレイと電源イベント監視 |
| `src/settings_server.*` | 設定画面と OAuth 用の簡易 HTTP サーバー |
| `src/calendar.*` | カレンダー差分取得と会議 URL 抽出 |
| `src/notification.*` | トースト通知と音量ブースト再生 |
| `src/http.*` | WinHTTP による HTTPS 通信 |
| `src/config.*` | 設定ファイルとスタートアップ管理 |
| `src/json.*` | 軽量 JSON パーサ・シリアライザ |
| `src/common.*` | 文字変換・日時・レジストリ・メモリ管理 |
| `tests/test_main.cpp` | 単体テスト |

## ライセンス

MIT
