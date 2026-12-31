# CLAUDE.md — FPV バンドモニタ 液晶版（ESP-SDR フォーク）

クラウドの Claude セッションから引き継いだプロジェクト。ユーザーとは日本語で話す（簡潔に。スマホで読むことが多い）。
詳しい仕様・配線・使い方は `README-fpv-lcd.md`。ここには作業に必要な前提と、決まったこと・未確認のことをまとめる。

## 何か

- ESP-SDR（ESPARGOS/esp-sdr, e74f2a4 から分岐）に、XIAO ESP32-C5 単体で動く FPV 5.8 GHz（FM-ATV）バンドモニタを追加したファーム。
- 対になる PC 版は別リポジトリ `fpv-band-monitor-c5`（ブランチ `lcd-firmware-stream`）。同じファームで PC 版にも液晶にも対応する。
- 追加コードは `main/fpv/`。ESP-SDR 側の変更は `main/families/c5_c6_c61/receiver.c`（`#if FPV_LCD_MONITOR` の `sdr_hw_*` と起動分岐、DC キャッシュの呼び出し）、`main/common/rx_recalibration*.{c,h}` と `rx_calibration_state.c`（DC キャッシュ、`#if FPV_LCD_MONITOR`）、CMake だけ。

## ビルド

- ESP-IDF は ESP-SDR が固定している版（`firmware-targets.json` の esp32c5、v6.2 系。クラウドでは commit 25fe69f を使った）。
- LovyanGFX は同梱していない：`git clone https://github.com/lovyan03/LovyanGFX components/LovyanGFX && git -C components/LovyanGFX checkout e2cc321`（1.2.32）。
- 液晶は 3.5" 静電容量式（Waveshare、ST7796S + FT6336U）だけ。**2.8" ILI9341 版と ResTouch 版は 2026-11-28 にコードごと削除**（`FPV_PANEL` も廃止）。
  ```
  idf.py -B build-fpvcap -D FPV_LCD_MONITOR=ON -D SDKCONFIG=build-fpvcap/sdkconfig \
    -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.esp32c5;sdkconfig.defaults.fpv-lcd" set-target esp32c5 build
  ```
- 切り替えは Kconfig ではなく CMake のビルドプロパティ（`FPV_LCD_MONITOR`）。Kconfig は requirements 展開時に見えないため。
- レイアウトは 320×240 単位で書いて `SX`/`SY` で 480×320 に拡大している（`ui.cpp`）。
- `-D FPV_LCD_MONITOR=ON` なしなら元の ESP-SDR。

## ウェブ書き込み（GitHub Pages）

- https://zubon2003.github.io/fpv-lcd/ … `web/`（ESP Web Tools 10.4.0、ESP32-C5 対応）。`.github/workflows/pages.yml` が `web/**` の push で公開する。
- 実験版ページ https://zubon2003.github.io/fpv-lcd/experimental/ … **ブランチ `lcd-video` の `web/experimental/`**（main には置かない、ユーザー指定）。github-pages 環境は main からしか公開できないため、`lcd-video` の `experimental-page.yml` が push で main の `pages.yml` を起動し（workflow_dispatch）、`pages.yml` が lcd-video の `web/experimental` を取り込んで公開する。実験版のファームは `build-fpvcap` で merge-bin して `web/experimental/firmware/fpv-lcd-xiao-c5-captouch35-exp.bin`、`index.html` と `manifest.json` の version（ソースのコミット）と SHA-256 を書き換えてコミットする。
- upstream の CI（`firmware.yml`、`rebuild-site.yml`）はこのリポジトリでは GitHub 上で無効にしてある（ファイルは upstream と合わせるため残す）。
- ファームは CI でビルドしていない。ページに置くのは 3.5" 静電容量式（`build-fpvcap`）。`build-fpvcap` で
  `python -m esptool --chip esp32c5 merge-bin -o <repo>/web/firmware/fpv-lcd-xiao-c5-captouch35.bin @flash_args`、
  `web/manifest-captouch35.json` と `index.html` の `version`（ソースのコミット）を書き換えてコミットする。
- 公開向けの README.md（液晶版の紹介・JLCPCB 発注・Web 書き込み・ケース）と MANUAL.md（操作マニュアル）も静電容量式だけを書く。元の ESP-SDR の README は README-esp-sdr.md。

## 守ること（ハマった点）

- **C5 の .bss は 0x40820000 未満で終わる必要がある**（その上は RF ダンプ領域）。今は 0x4081f578 で余裕は約 2.7 KB（2026-11-28）。大きいバッファは静的に置かず heap/PSRAM（`big_alloc`, `CONFIG_SPIRAM`, `SPIRAM_USE_CAPS_ALLOC`）。ビルド後に `grep "_bss_end = " build-*/esp_sdr.map` で確認。
- C5 には FPU が無い：DSP は整数（1024 点 FFT、Q31 係数、MULH、段ごとに 1/2）。旧 64bit 版は `FPV_FFT_REF` で残してある。
- `-Werror`：snprintf の切り詰め警告に注意（バッファは余裕を持たせる）。C++ では `gpio_config_t` を指定子初期化しない。
- monitor ビルドでは `common/spectrum.c`（SPEC）を外している。
- **DC キャッシュ**（`rx_recalibrate_cached`、FPV ビルドのみ）：upstream は周波数を変えるたびに DC を測り直す（AGC 発振対策、upstream #5/#6/#9）。5 GHz では 1 回 27〜30 ms で、掃引の 7 割を占めていた。LO ごとに `phy_param` の DC 部分（+288, +384〜639, +714, +912〜975 の 324 バイト）を heap に保存し、2 回目からは書き戻して `phy_set_rx_gain_table` だけ呼ぶ（約 1 ms）。PHY が裏で DC を測り直したら（自分以外で `dc_generation` が進んだら）と 30 秒で捨てる。範囲は CALPROBE で `phy_param` の差分から決めたもの：**ESP-IDF を上げたら `-D FPV_CALPROBE=ON` で測り直す**（`CALPROBE <MHz>` = 段階ごとの時間と変わったバイト、`CALCACHE 0|1` = A/B）。
- このPCの環境：ESP-IDF 25fe69f は `C:\esp\idf-25fe69f`（v6.0.2 の `C:\esp\v6.0.2` とは別）。`python` が 3.9 を指すので、export.ps1 の前に Python 3.13 を PATH の先頭に置く。

## テスト（ホスト、ESP-IDF 不要）

`tests/fpv_host/`（Python は numpy / Pillow 入りのシステム Python。PC 版リポジトリのパスを引数に渡す）：
- `python3 check_dsp.py <pc版>` … PSD・掃引・平均・リングを PC 版 Python と比較（≤0.011 dB）。
- `python3 check_link.py <pc版>` … 疑似端末で偽ファーム ↔ PC 版の受信（auto→fft、NOLCD、格子、重心）。
- `python3 render_previews.py <pc版>` … 画面 PNG（`previews/screen35_*`、480×320）。
- `cycles/` … unicorn で RV32 命令数を数える速度見積もり。

## 決まった仕様（ユーザーの指定）

- モード：4CH = E2 E1 F3 F5、4CH2 = **E1 A8 A5 F5**、4CH3 = **R2 F1 R4 R5**（2026-10-14 追加）、3CH = **E1 F1 F4**、1CH = ±15 MHz。**1CH はグループに属する**（2026-10-14 ユーザー指定）：カードで入り、◀▶ はグループ内、中央でグループに戻る、色はグループでの色。Settings.mode はグループ、single は index | 0x80（1CH 表示中）。NVS "set3"（旧 "set2"/"set" はグループに変換、1CH は 4CH に）。
- 色：3CH・4CH（と PC の複数ch）は周波数の低い順に 赤・緑・青・黄（2026-10-14 ユーザー指定）。1CH は従来の固定色。
- Wi-Fi（2026-10-14）：`FPV WIFI <ch> [ms]` と、モード一覧の**グループごとの WiFi ボタン**。ch100〜177 のうちそのグループに Direct / IMD（2×VTX−WiFi、2×WiFi−VTX、17 MHz 判定）になる ch だけを事前計算して 1.2 s ずつ聞き、FPV チャンネルごとに OK / Direct / IMD を出す（画面の文言は英語：ユーザー指定）。ESP-SDR が NULL モード＋promiscuous で Wi-Fi を起動しているのを使い、`sdr_hw_wifi_listen` で AGC にして `esp_wifi_set_channel` → コールバックで集計 → `rx_ready=false` で SDR に戻す（DC は dc_generation で自動再測定）。**送信しない**（scan_start・80211_tx は使わない。ユーザーが気にした点）。占有幅はビーコンの HT/VHT operation IE から。バッファは heap（.bss 余裕 約 2.8 KB）。書き込みの merged bin は NVS も上書きするので設定が初期化される。
- グループ内 IMD（2026-10-16〜17）：WiFi check の各行に、WiFi とは別にグループ自身の **1st（他チャンネルとの間隔 ≤20 MHz、`FPV_GROUP_ADJ_MHZ`）** と **3rd（2A−B・A+B−C が他チャンネルから ≤15 MHz、`FPV_GROUP_IMD_MHZ`）** をオレンジ・小さいフォント（F_XS）で、それぞれ一番近いもの＋件数を出す（E1・A8 は両方）。帯グラフに 3rd の積を破線。**4CH3 は WiFi ボタンなし**（`has_wifi_page`、`FPV WIFICHECK` も ERR）。
- **内蔵の起動画面は 2026-12-29 から YUVIC 杯の 480×320 画像そのもの**（ユーザー指定。`make_logo.py --full yuvic_screen.png` で logo.h が RGB565 の全画面 `SPLASH_FULL_PX`（300 KB、flash の rodata）になり、`draw_builtin_splash` は文字を足さない。元画像 `main/fpv/logo/yuvic_screen.png` はアップしない）。以前の SKN ロゴは引数なしの make_logo.py で戻せる。
- スプラッシュのロゴ（2026-10-17 SKN、2026-12-08 に 3 つ並び、**2026-12-09 に SKN 1 つへ戻す**（ユーザー指定、高さ 232 px、jpg の灰色の地は黄色の濃度にして真っ黒に）。3 つ並び（左 WTW KOFU・中央 YUVIC・右 SKN、120 px）は `make_logo.py --three`）：`main/fpv/logo.h`（ロゴごとに 256 色パレットの 8bit、`logo/make_logo.py` で生成、`--preview` で splash_preview.png）はリポジトリに入れる。**元画像 `main/fpv/logo/{skn_logo.jpg,kofu.png,yubic.png}` はアップしない**（SKN はユーザー指定、他も同じ扱い、`.git/info/exclude`）。kofu.png はスクリーンショットなので円の部分だけ切り抜く。
- 起動画面の差し替え（2026-12-09）：`web/splash.html` で 480×320 の画像をそのまま（他のサイズは縦横比を保って黒地に収める。「ロゴを並べて作る」は 2026-12-10 にユーザー指定で削除）、esptool-js 0.7.1 でパーティション `splash`（data 0x40、0x410000、320 KB、`partitions.csv`）だけ書く。中身は 32 バイトのヘッダ（"FSPL"、version 1、w、h、len、zlib CRC-32、リトルエンディアン）＋ RGB565 ビッグエンディアン。ファームは起動時に読んでヘッダか CRC がだめなら `logo.h` の内蔵ロゴ（`draw_custom_splash` in splash.cpp）。ページは 0x8000 の領域表を読んで `splash` が無ければ「先にファーム」と出す。merged bin はアプリの終わりまでなので、ファーム更新では消えない（ESP Web Tools の消去では消える）。「元に戻す」は先頭 4 KB を 0xFF にする。最後に書いた画面はページが localStorage（`fpv-lcd-splash-last`、PNG の data URL）にも保存し、次に開くと最初から選ばれている（2026-12-09 ユーザー指定）。 **Mac では readFlash が「Serial data stream stopped」で失敗する**（2026-12-29、ユーザーの実機）ので、ページはまず 0x8000〜0x8c00 の MD5（`flashMd5sum`）を既知の表（`KNOWN_TABLE_MD5`）と比べ、一致すれば 0x410000 を使い、違うときだけ読む。partitions.csv を変えたらこの MD5 も更新する。
- 映像の簡易表示（2026-12-28 にブランチ `lcd-video` で作り、実機で同期と更新を確認。**2026-12-29 に main へ統合して正式版**（ユーザー指定））：スペクトラムかウォーターフォールを短くタップ（グループでも 1CH でも）か `FPV VIDEO` で白黒表示、下段のカードは 1CH（ユーザー指定：グラフ→映像、カード→1CH で統一）（`video.c`）。映像ページのボタンは CLOSE / CH < / CH > / AUTO / HOLD（+1/-1 はユーザー指定で廃止）。AUTO でオートスキャン（`scan.c`、ユーザー指定：途切れたら映像のある周波数を探して表示、チャンネルも出す）。Settings.autoscan に保存。ゲインは映像専用の自動（`vid_gain`）で、SETUP の GAIN はスペアナ専用（ユーザー指定：分ける）。中央値は `s_scratch` を借りる（表示中は掃引が止まっているため）。
  - **信号は 40 MS/s の連続ストリーム**（2026-12-31、ブランチ `iq-ring`。それまでの時刻指定の取り込み 40/20/10 MS/s と `FPV VRATE` はユーザーの了承で廃止）。C5VRX と同じく MODEM_DIAG の I/Q 上位 4 ビットを GPIO 2,3,4,5,7,25,27 で折り返して PARLIO RX → GDMA の環状バッファ（`iq_ring.h`、48 KB = 1.2 ms）。I の最下位は常に 0。この 7 本のピンは何もつながないこと。アナログフィルタは 18 MHz（`FPV_VIDEO_BW_MHZ`）。
  - 1 ブロック 8192 出力（819 µs、12 本）。復調（2 サンプルに 1 つ、約 20 B/µs）は DMA（40 B/µs）より遅いので、最初の 4032 B が来たら DMA を追いかけて復調し、1 周回って追い越されたところで切る（`stream_demod`）。`bb` はリングの後ろの内部 RAM（`sdr_hw_stream_spare`）：PSRAM（40 MHz quad）は約 20 B/µs で間に合わない。
  - 20 MHz 隣のチャンネルは 2 サンプル復調では DC に折り返して見える：隣り合うサンプルの位相差の平均 `adj` が `VID_ALIAS_ADJ` を超えたブロックは捨てて探し直す（AUTO が E1 で E2 を映していた件）。
  - 1 コマはそろってから表示（`pic` に描き、`video_present` で `s_vid_front` に写して UI が全部描く）。240 本は奇数フィールド（偶数は 250 ms 埋まらない行だけ）、SETUP の 120 LINES は 2 行ずつどちらのフィールドでも（ユーザー指定）。ロック中は受信タスクを UI より上の優先度に（探索中に上げると idle が止まって task watchdog）。実測（5705）：240 本 約 4.6 枚/秒、120 本 約 7 枚/秒。
  - **内部 RAM はほぼ満杯**（.bss の終わりは 0x40820000 以下に）。
  - **未対策**：極性が反転した映像は、合成信号（video_sim）で 10 秒たっても同期しない（1 ブロック 12 本だと反転した絵でも水平同期の格子が合い、`inv_miss` が増えない）。時刻指定の取り込み（約 6 本）では 2〜10 秒で同期していた。
  - ファームの構成（2026-12-31 に monitor.cpp を分割）：`monitor.cpp`（LCD・電源・掃引ループ・UI タスク）、`settings.cpp`、`fpv_command.cpp`（USB）、`wifi_scan.cpp`、`video_rx.cpp`（映像の受信）、`splash.cpp`。共有するものは `monitor.hpp`。
- 帯域マークは **9 MHz と 17 MHz**。
- 測定は **直近 10 掃引の単純平均**（10 掃引分をメモリに保存、Q58 の整数累積で正確）。
- UI（2026-10-14 整理）：モードは左上のチャンネル表示 → モード一覧、1CH はチャンネル表（A E F R）／カードを押してズーム／1CH 中央で戻る。カードはずれが主役（地の色もずれの色）。セットアップは GAIN・DETECT・INFO・SCREEN（ROTATE 180）のみ。ROTATE 180 は setRotation を 1↔3 にするだけ（タッチも LovyanGFX が回す）で、押した時点で NVS に保存（2026-11-22）。同じ行に **FIXED SCALE**（2026-12-02 ユーザー指定）：オンでスペクトル縦軸とウォーターフォールの色を決まった値 `FPV_FIXED_LO_DB`/`FPV_FIXED_HI_DB`（−90/0。−40 では強い VTX が上でつぶれた：2026-12-02）に固定、押した時点で保存（Settings.fixed_scale、rot180 の後ろに追加）。**タッチ校正は 2026-11-28 に全部削除**（セットアップの CALIBRATE、起動時の長押し、初回の校正画面）：友人の実機でタッチがずれ、erase して書き直したら直った（保存された校正値が原因とみた）。起動時に旧キー `tcal`/`tcal35`/`tcalcap` を NVS から消す。飽和は受信側で ADC のレール（±510）を数え、1 % 以上で SAT 表示（STATE の clip=千分率）。
- 電池：3.30 V 未満が 3 回でディープスリープ、起動は 3.40 V 以上、休止中は 60 秒ごとに測って 3.70 V で復帰。
- USB：`FPV` で始まる行が独自プロトコル（`main/fpv/link.h`）、それ以外は ESP-SDR の I/Q コマンド（5 秒のリース）。PC 版は **auto（FPV? に答えれば fft、だめなら iq）/ iq / fft** をボタンで選べる。`FPV NOLCD` で液晶を消して掃引だけ（STREAM OFF・送信失敗・FPV LCD・タップで復帰）。

## 実機で未確認（次にやること候補）

- 掃引速度：実測（2026-10-09、3.5"、PC の 4CH 相当 9 ホップ）は DC キャッシュ前 1.34 / NOLCD 2.47、**後 2.96 / NOLCD 6.3 sweeps/s**。液晶ありは描画（約 0.18 s/掃引）が次の律速。
- 3.5" 静電容量式（ST7796S + FT6336U）はジャンパ線で実機動作（2026-10-14、XIAO MAC 10:BD:A3:CF:81:00）。ケーブルの並びは `fpv_config.h` のコメントどおり（タッチは INT / RST 表記）。結線図は `web/wiring/captouch35.html`（GitHub Pages で公開）。本体基板は FFC 版 `hardware/captouch35_ffc/`（KiCad 8、`jlcpcb/` にガーバー・BOM・CPL。生成スクリプトはリポジトリに置かない：2026-11-22 ユーザー指定）。旧 15 ピン版 `xiao_captouch35_board` と ResTouch 用下駄基板 `xiao_restouch35_adapter` は 2026-11-22 に削除。書き込み後に RTS リセットで抜けないときは watchdog リセットか RESET ボタン。
- 5833 MHz 以上の LO ではホップ端（±23〜27 MHz）が −2〜−4 dB 落ち、min 合成で LO 位置（5807, 5833, 5858 など）に谷が出る。upstream の C5 帯域は全幅約 48 MHz（±24）。対策案：近い方のホップを使い 6 dB 以上高いときだけ min（未実装）。
- 消費電流（見積もり：220〜280 mA、NOLCD 約 100 mA、スリープ 30〜100 µA）。
- さらに速くするなら FFT の radix-4 化が次の候補。

## コミット

- 2026-10-10 から作者はユーザーの git 設定（zubon2003）。それ以前は中立名 `fpv-lcd <fpv-lcd@localhost>`。
- ゲインの既定は 25（ユーザー指定）。
- GitHub：https://github.com/zubon2003/fpv-lcd（公開、ブランチ `main`。bundle の `master` を改名）。push はユーザーに確認してから。
- ライセンスは ESP-SDR に合わせて GPL-3.0。
