# 98Pi Zero2W — ライセンスと第三者の著作物について

98Pi Zero2W は **Raspberry Pi Zero 2 W** 用の PC-9801 エミュレータです。

- 作者: **mochimochi-man**
- 連絡先: **X [@MochimochimanEX](https://x.com/MochimochimanEX)**

この文書は `LICENSE.md`（英語・正式版）の参考訳です。両者が食い違う場合は `LICENSE.md` が優先します。

以下で触れるライセンスの全文は [`licenses/`](licenses/) に、OS の分は SD カード一式の `LICENSES/` にあります。

---

## 1. 概要

| | |
|---|---|
| このプロジェクトのために書いたコード | **MIT** — §2 |
| プログラムに内蔵したフォント・ライブラリ・録音 | 寛容なライセンスまたはパブリックドメイン — §4 |
| SD カード一式の OS（Linux、BusyBox、BlueZ、glibc ほか） | それぞれのライセンス。**GPL・LGPL を含みます** — §5 |
| OS のソースコード | 1.3.0 のリリースページの `98Pi_Zero2W-1.3.0-os-sources.zip` — §5 |
| NEC の PC-9801 の ROM・BIOS・フォントデータ | **含みません** — §3 |

SD カード一式は別々の著作物の集まりです。エミュレータ本体は作者のもので MIT です。Linux 上の通常のプログラムとして動き、
C ライブラリ・alsa-lib・libdrm と動的にリンクします。それ以外の部分は、それぞれの作者のライセンスのままです。

---

## 2. このプロジェクトのために書いたコード

MIT ライセンス（Copyright (c) 2026 mochimochi-man / Uh）。全文は `LICENSE.md` §2 を参照してください。

**対象:** `app/`、`core/`（CPU・デバイス・映像・音・ディスク媒体を含むエミュレートするマシン全体）、`pal/`、`rom_src/`、
`os/`（Buildroot の外部ツリー：設定・起動スクリプト・パッケージ定義）、`tests/`、`tools/`、最上位の `CMakeLists.txt`。

**対象外:** `third_party/`（§4.1、§4.2）と楽器の録音（§4.4）。

---

## 3. 意図して含めていないもの

- **NEC の PC-9801 の BIOS・ITF・CGROM のデータは、どの形でも含みません。**
  - プログラムに内蔵した BIOS（`rom/PC98N.ROM`）は独自の実装で、`rom_src/pc98_bios_native/pc98n.asm` から
    1 バイトも違わずに再現できます。NEC のコードも他社 BIOS のコードも含みません。EPSON の BIOS.ROM と照合して、
    16 バイト以上一致する箇所はなく、自身以外の著作権表示もありません。
  - IDE のオプション ROM（`rom/HDDROM.BIN`）は、このプロジェクトのために書いた `rom_src/hddrom/hddrom.asm` から作ります。
  - 内蔵フォント（`rom/FONT_ESP.ROM`）は、パブリックドメインの東雲フォントから `rom_src/mkfont_esp.py` で作ります（§4.3）。
    実機のキャラクタジェネレータの吸い出しではありません。
  - メニューで SD カード上の実機の ROM を指定することはでき、その場合はそちらが優先されます。吸い出しの用意は利用者の責任です。
- **ディスクイメージ・ゲームなど、エミュレートするマシン用のソフトは含みません。**

---

## 4. プログラムに内蔵した第三者の著作物

### 4.1 M+ FONTS（M PLUS 1p）— SIL Open Font License 1.1

メニューのフォント `third_party/fonts/MPLUS1p-Regular.ttf`、`MPLUS1p-Medium.ttf`。Copyright 2016 The M+ Project Authors。
`licenses/OFL-1.1-MPLUS.txt` を参照してください。

### 4.2 stb_truetype、stb_image_write — Sean Barrett

`third_party/stb/`。パブリックドメイン、または MIT の選択。`licenses/stb.txt` を参照してください。

### 4.3 東雲フォント — パブリックドメイン

内蔵の `FONT_ESP.ROM` を作るのに `rom_src/mkfont_esp.py` が使います。作者: 古川泰之、2001-2004 /efont/ Project。
`licenses/Shinonome.txt` を参照してください。

### 4.4 VSCO 2 Community Edition — CC0-1.0

オーケストラ（`core/sound/samples/`、プログラムに内蔵）とシンフォニー（SD カード一式の `98Pi_Zero2W/SYMPHONY.BNK`）の
楽器の録音は、VSCO 2 Community Edition（<https://github.com/sgossner/VSCO-2-CE>）から加工したものです。
CC0-1.0 のため、改変・再配布に許可や表示は要りません。本文と取得した版は `core/sound/samples/` と `symphony/` にあります。

---

## 5. SD カード一式の OS

SD カード一式（1.3.0 のリリースページ https://github.com/mochimochi-man/98Pi_Zero2W/releases の `98Pi_Zero2W-1.3.0-sd.zip`）には、`os/configs/98pi_zero2w_release_defconfig` から
Buildroot 2026.02.3 で作った最小構成の Linux が入っています。

### 5.1 ソースコードのあるソフトウェア

パッケージと版・ライセンスの一覧は `LICENSE.md` §5.1 の表を参照してください。主なものは次のとおりです。

- Linux カーネル（Raspberry Pi 版 6.12.61）、BusyBox 1.37.0 — GPL-2.0
- glibc 2.41 — LGPL-2.1+
- GCC ランタイム（libgcc、libstdc++、libatomic）14.3.0 — GPL-3.0（GCC ランタイムライブラリ例外付き）
- BlueZ 5.79 — GPL-2.0+、LGPL-2.1+
- readline 8.3 — GPL-3.0+
- alsa-lib 1.2.15.3 — LGPL-2.1+、alsa-utils 1.2.15.2 — GPL-2.0

これらすべての完全なソースコードは、パッチとビルド設定を含めて、同じリリースページの **`98Pi_Zero2W-1.3.0-os-sources.zip`** にあり、
SD カード一式と並べて公開しています。Buildroot 2026.02.3 本体と、C ライブラリと GCC ランタイムの元になった
ツールチェーン（Bootlin aarch64 glibc stable 2025.08-1）の記録も入っています。

### 5.2 ソースコードのないファームウェア

- **Raspberry Pi の起動ファームウェア**（`bootcode.bin`、`start.elf`、`fixup.dat`）、Copyright Raspberry Pi Ltd / Broadcom。
  Raspberry Pi で使う場合に限り、バイナリのまま再配布できます。条件は `LICENSES/os/rpi-firmware-*/boot/LICENCE.broadcom`。
- **Wi-Fi / Bluetooth チップのファームウェア**（`brcmfmac_sdio-firmware-rpi`）、Copyright Broadcom Corporation、
  Cypress Semiconductor Corporation、Synaptics。各社のチップで使う場合に限り、改変せずに再配布できます。
  条件は `LICENSES/os/brcmfmac_sdio-firmware-rpi-*/LICENSE`。

---

## 6. 再配布する場合

1. **この文書と `licenses/` を一緒に渡し**、SD カード一式の `LICENSES/` も残してください。
2. **SD カード一式やそれから作ったものを渡す場合は、OS のソースコードも入手できるようにしてください。**
   `98Pi_Zero2W-1.3.0-os-sources.zip` を一緒に渡すのが簡単です。GPL と LGPL がこれを求めています。
3. 再配布するソースの**著作権表示を残してください。**

---

## 7. 商標

PC-9801、PC-98、NEC は日本電気株式会社の商標です。Raspberry Pi は Raspberry Pi Ltd の商標です。
Bluetooth は Bluetooth SIG, Inc. の商標です。HDMI は HDMI Licensing Administrator, Inc. の商標です。
これらは、本ソフトが何の上で動き、何をエミュレートするかを示すためだけに使っています。
本プロジェクトは、これらのいずれとも提携・承認・後援の関係にありません。

## 8. 無保証

上記のどのライセンスもすべての保証を否認しており、本プロジェクトも同様です。趣味のエミュレータですので、自己責任でお使いください。
