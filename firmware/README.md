# ビルド済みファーム（映像の簡易表示・オートスキャン版）

`fpv-lcd-video-xiao-c5.bin`：XIAO ESP32-C5 + Waveshare 3.5" 静電容量式。ソースはコミット `6def406`。**実機では未確認。**

オフセット 0x0 に書く（8 MB フラッシュ用。保存した設定は初期化される）：

```
python -m esptool --chip esp32c5 -p PORT write-flash 0x0 fpv-lcd-video-xiao-c5.bin
```

SHA-256: `07127c3dab5eb53f0c0755308cbeb6d81d42c15b9739a3c85835b352eef7c155`
