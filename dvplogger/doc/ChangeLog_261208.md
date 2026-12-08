# v0.1.5 — Bluetooth HID対応・SO2R・コンテスト運用機能改良

v0.1.4 (2026-09-30) 以降の主な変更。Bluetooth HIDおよびマウス操作は実験的機能です。

## Bluetooth HID / キーボード

- Bluetooth Classic HIDおよびBLE HIDの検出・接続機能を追加しました。既存のBluetooth SPPとは別の入力経路です。
- Webの `/ble` からデバイスのスキャン、接続、切断、Classic HIDの自動再接続などを設定できます。すべての機種での動作を保証するものではありません。
- 英数字・編集・カーソルキーなどの長押しリピートを追加しました。開始500 ms、間隔50 ms。PTT、Enterなど誤操作につながるキーは対象外です。

## マウス・タッチパッド（実験的機能）

Terminalで `mouse 1` を実行すると有効になります。起動時は無効です。`mouse 0` で停止、`mouse status` で状態を表示します。

| 操作 | 機能 |
|---|---|
| 左クリック | Radio 1/2のフォーカス切替 |
| 左ダブルクリック | Bandmap選択局へのQSY |
| ボタンを押さず上下に移動 | Bandmap局選択 |
| 素早く上へ移動 | Bandmap先頭へ |
| ボタンを押さず左右に移動 | Radio 1/2の使用バンド間でBandmap表示を切替 |
| 右クリック | PHONE運用中のモード選択（バンドに応じてUSB/LSB/FM） |
| 右長押し（500 ms以上）または中クリック | CW/PHONE周波数バンク切替 |

`mouse sensitivity 40`、`mouse fast 80` でジェスチャー閾値を設定できます（数値は初期値）。送信中・Satellite運用中などには操作を抑止します。

## SO2R / Dueling CQ

- 2台の無線機で交互にCQを送出するALTCQを改善しました。
- SO2Rの2台を設定してCALLSIGN欄で `ALTCQ` を実行すると開始、`ALTCQOFF` で終了します。
- CALLSIGN入力開始またはEscで一時停止、Ctrl+Enterで再開します。再開にはCALL欄や送信状態などの条件があります。
- PTT、CWキーイング、送受信切替とCQ送出完了の連携を改善しました。

## Contest / Logging

- ALL JA0の独立した定義 `JA0-35` (3.5 MHz)、`JA0-7` (7 MHz)、`JA0-18` (1.8 MHz) を追加。コールサインに基づくマルチ・得点処理と対象バンドの確認を実装しました。
- JA9 HFのエリア内外マルチ処理を見直し、集計不整合調査用の診断を追加しました。
- ALL九州の `JA6Int` / `JA6Out` を追加しました。
- KCWAの交換ナンバー判定を改善しました。

## Bandmap / DX Cluster

- Contest切替時の既存スポット保持と、MAKEDUPE中のBandmap更新・DUPE再評価の連携を改善しました。
- 不正なコールサインの除外と、JA局限定・CALLHIST登録局限定・移動局許可のフィルターを追加しました。WebのCluster spot filterで設定し、Saveで保存します。
- Terminalの `spotfilter` で統計表示、`spotfilter reset` で統計リセットができます。

## CAT / ATU / PTT

- FTX-1の内蔵ATU制御とAlt+TのTUNE動作を改善しました。
- 外部ATUのモード変更・PTT・TUNE制御のタイミングを見直しました。
- SO2Rの送信先・キーイング制御を改善しました。

## 10月7日リリース候補版からの改善も含む

- Mini (HW1)のDUPECHECK/CALLHISTデータ構造・MAIN/SUBCPU配置を省メモリ化。
- Web/Network/SDアクセスの一時メモリ共有・ストリーミング化。
- READQSO、DUMPQSO、ADIF、CSV、JARL log、Cabrilloなどのログ出力をバッチ・バックグラウンド処理に整理。Cabrilloでは対象Contestを選択可能。
- ZMERGE/ZMERGENEWの速度・安定性・重複処理を改善。QSO log書き込みをsingle-writer化。
- SatelliteのAOS表示とTLE更新を改善。更新失敗時は既存の正常なTLEを保持。
- Rig設定 `NP:1` で定期CAT pollingを停止可能（ICOMのトランシーブ動作を想定）。
- Contest設定の自動保存を改善。
- `version`、Web `/status` および起動画面でMAINのリリース番号とビルド日時を確認可能。

## 更新方法

Mini (HW1) / Wide (HW3) に対応した `binaries.zip` を使用してください。MAINとSUBCPUは同じリリースに更新してください。更新前にSD上のログと設定をバックアップしてください。

MAIN更新後、対応機種ではTerminalの `flasher` で内蔵SUBCPUイメージを書き込みます。SPIFFSが必要な場合は同じ機種の `subcpu/spiffs.bin` をSDへ転送し、`flashersd spiffs` を実行してください。再起動後、`version` またはWebの `/status` でMAINのバージョンを確認できます。各機種の `CRC32SUMS.txt` は配布ファイルの確認用です。詳しい書き込み方法はリポジトリのREADMEを参照してください。
