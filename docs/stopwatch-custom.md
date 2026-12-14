# M5Stack StopWatch カスタムプロファイル要件

本リポジトリでは、`esp32/devices/sdkconfig.custom-m5stack-stopwatch` に M5Stack StopWatch 向けの独自設定を集約する（`tools/muse/board.sh` および CI が自動で読み込む）。

## 有効化する独自設定

1. **日本語字幕フォント最適化（Flash 容量確保）**
   - `CONFIG_MUSE_CJK_FONT=y`
   - `CONFIG_MUSE_CJK_FONT_NOTO_JP=y`
   - 理由：Unifont 全 CJK（約 1.23 MB）では `ota_0`（4 MB）の空きが約 508 KB に逼迫するため、Noto Sans JP Medium 16px / 2bpp の日本語サブセット（かな・記号・全角・JIS 第1水準・2010年常用漢字追加分 `U+20B9F` 含む、約 239 KB）へ差し替え、今後の TailTiny・独自 UI 追加に向けて約 1.43 MB（36%）の空きを確保する。

2. **誤操作防止の UI・入力設定**
   - `CONFIG_MUSE_HIDE_POWER_HINT=y`：画面左下の電源ヒントアイコン（非インタラクティブ）を非表示にする。
   - `CONFIG_MUSE_DISABLE_POWER_LONG_OFF=y`：物理電源ボタンの 1.5 秒長押しによる意図しないシャットダウンを無効化する（短押しの画面スリープ／復帰、および `Settings > Power off` からの電源 OFF は維持）。
   - `CONFIG_MUSE_DISABLE_MAIN_VOLUME_SWIPE=y`：メイン画面での上下ドラッグによる誤音量変更を無効化する（音量変更は `Settings > Sound > Volume` から操作）。

## 互換性・安全要件

- 本家ボード定義 `esp32/devices/sdkconfig.muse-m5stack-stopwatch` は変更せず、カスタムオーバーレイで上書きする。
- `tools/muse/board.sh` はカスタムオーバーレイが存在する場合に専用ビルドディレクトリ（`build-muse-m5stack-stopwatch-custom/`）を使い、標準ビルドのキャッシュと混在させない。
- NVS（Wi-Fi・プロキシ・ペアリング・SDK トークン）を保持するため、書き込み時は `erase-flash` を行わない。
- `sdkconfig.custom-m5stack-stopwatch` を編集した場合は、必要なら `build-muse-m5stack-stopwatch-custom/sdkconfig` の `CONFIG_GADGET_SDK_TOKEN` を退避したうえで `sdkconfig` を削除し再ビルドする。

## サードパーティライセンス表記

- `esp32/components/muse/fonts/muse_font_cjk_noto_jp_16.c`: Noto Sans JP Medium（Adobe / Google, `https://github.com/notofonts/noto-cjk`）のサブセット変換物。SIL Open Font License 1.1（全文は `esp32/licenses/LICENSE-noto-sans-jp.txt`）。
