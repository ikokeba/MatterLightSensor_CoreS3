# LightSensor_byMatter_CoreS3

M5Stack CoreS3 と BH1750 を使い、照度を Matter の温度センサー値として送信する
プロジェクトです。Alexa 側で見やすい値になるようにスケーリングしています。

## ハードウェア
- M5Stack CoreS3
- BH1750（Grove Port A: SDA=GPIO2, SCL=GPIO1）

## 機能
- Matter 温度センサーエンドポイント（照度を温度として送信）
- UART コマンドでコミッションウィンドウを開く
- UART コマンドでデコミッション（factory reset）
- コミッション中に 30 秒ごとのカウントダウンを UART に表示

## セットアップ
1. `src/secret.h.example` を `src/secret.h` にコピーし、Wi-Fi 情報を設定:
   - `WIFI_SSID`
   - `WIFI_PASSWORD`
2. PlatformIO でビルド・書き込み:
   - `platformio run -t upload`
3. シリアルモニタを 115200 bps で開く

## UART コマンド
- `P` + 改行: コミッションウィンドウを開く（既にコミッション済みなら無視）
- `D` + 改行: デコミッション（factory reset）
- その他の入力: ヘルプを表示

コミッション開始時は手動ペアリングコードを UART に出力します。

## 現在の調整値
- 照度スケーリング: `0.1`（温度として送信）
- BH1750 I2C 周波数: `50 kHz`

## 注意
- 起動時に自動でコミッションしません。
- 既にコミッション済みの場合、`P` は無視されます。
- 再コミッションする場合は `D` を実行してください。
- `src/secret.h` は Git 管理外です。
