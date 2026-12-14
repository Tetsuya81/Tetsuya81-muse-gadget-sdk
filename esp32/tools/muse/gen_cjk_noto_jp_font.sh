#!/bin/sh
# Regenerates components/muse/fonts/muse_font_cjk_noto_jp_16.c: Noto Sans JP
# Medium at 16 px, 2 bpp, for CJK punctuation, kana, fullwidth forms,
# JIS X 0208 Level 1 kanji (2,965), and 2010 Joyo Kanji additions outside Level 1.
# Needs curl, python3 and npx.
set -eu

HERE="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="$HERE/components/muse/fonts/muse_font_cjk_noto_jp_16.c"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

curl -fsSL -o "$TMP/noto_jp.otf" \
    "https://github.com/notofonts/noto-cjk/raw/main/Sans/SubsetOTF/JP/NotoSansJP-Medium.otf"

KANJI=$(python3 - <<'PY'
cps = set()
# JIS X 0208 Level 1 kanji: EUC-JP rows 16..47 (0xB0..0xCF), cols 1..94 (0xA1..0xFE)
for hi in range(0xB0, 0xD0):
    for lo in range(0xA1, 0xFF):
        try:
            ch = bytes([hi, lo]).decode("euc_jp")
            if len(ch) == 1:
                cps.add(ord(ch))
        except UnicodeDecodeError:
            pass

# 2010 Joyo Kanji additions outside JIS Level 1 (including official U+20B9F and BMP variants)
JOYO_EXTRA = (
    "曖宛嵐畏萎椅彙茨咽淫唄鬱怨媛艶旺岡臆俺苛牙瓦楷潰諧崖蓋骸柿顎葛釜鎌韓玩伎亀毀畿"
    "臼嗅巾僅錦惧串窟熊詣憬稽隙桁拳鍵舷股虎錮勾梗喉乞傲駒頃痕沙挫采塞埼柵刹拶斬恣摯"
    "餌鹿叱\U00020B9F嫉腫呪袖羞蹴憧拭尻芯腎須裾凄醒脊戚煎羨腺詮箋膳狙遡曽爽痩踪捉遜汰唾堆戴誰"
    "旦綻緻酎貼嘲捗椎爪鶴諦溺填塡妬賭藤瞳栃頓貪丼那奈梨謎鍋匂虹捻罵剥剝箸氾汎阪斑眉"
    "膝肘阜訃蔽餅璧蔑哺蜂貌頬頰睦勃昧枕蜜冥麺冶弥闇喩湧妖瘍沃拉辣藍璃慄侶瞭瑠呂賂弄"
    "籠麓脇"
)
for ch in JOYO_EXTRA:
    cps.add(ord(ch))

print(",".join(hex(c) for c in sorted(cps)))
PY
)

npx -y lv_font_conv@1.5.3 --font "$TMP/noto_jp.otf" --size 16 --bpp 2 \
    --format lvgl --lv-font-name muse_font_cjk_noto_jp_16 --no-compress \
    -r 0x3000-0x30FF -r 0xFF00-0xFFEF -r "$KANJI" -o "$TMP/font.c"

sed -e 's|#include "lvgl/lvgl.h"|#include "lvgl.h"|' -e "s|$TMP/||g" "$TMP/font.c" > "$OUT"
echo "wrote $OUT"
