# 98Pi Zero2W

![98Pi Zero2W](98Pi_Zero2W_logo.png)

![98Pi Zero2W menu](98Pi_Zero2W_menu.png)

**Raspberry Pi Zero 2 W 用 PC-9801 エミュレータ**です。M5Stack TAB5用の拙作「98TAB5」を
最小構成の Linux の上で動くように移植しました。映像と音声は HDMI に出力します。

English: [README.en.md](README.en.md)

---

## 1. 特徴

### 互換 ROM 内蔵

簡易 BIOS とパブリックドメインのフォントを内蔵しています。
**実機の ROM が無くても、配布の SD カード一式だけで起動します。**
ただし、俗にいう NEC プロテクトには対応しませんので、 NEC 製 MS-DOS やこれを含むゲームを利用されたい方は、
実機から BIOS を抽出する必要があります。また、 N88(86)-BASIC には著作権の都合上、対応しません。

### HDMI 出力

映像と音声を HDMI で出力します。

### キーボード / マウス / ゲームパッド

USB（基板の USB 端子。OTG 変換が必要）と Bluetooth の機器が使えます。
Bluetooth 機器はメニューの **Bluetooth** でペアリングします。

### メニュー

**F11 / F12 / Pause / マウスの中央ボタン**のいずれかで内蔵メニューが開きます。
マウスでもキーボードでも操作できます。

### ステートセーブ

メニューの **ツール → ステートセーブ** で、実行中の状態を SD カードに 10 個まで保存し、あとで読み込めます。
保存先は SD カードの `98Pi_Zero2W/STATE/` です。

### スクリーンショット

画面のハードコピーを SD カードに PNG 形式で保存します。

### SD カードリーダー / ディスクイメージリーダー

基板の USB 端子を PC につなぐと、SD カード全体、またはマウント中のディスクイメージの中身を
PC の USB ディスクとして読み書きできます。PC 側で取り出すと元に戻ります。

### 386 命令簡易対応

メニューの **CPU: 80286 + 386** で、386 命令を使うリアルモードのソフトが一部動作します。
プロテクトモードには対応しません。

### 音源モード

**FM 音源** は **オリジナル、ホール、シンセサイザー、オーケストラ、シンフォニー** の順です。
シンフォニーは SD カードの `98Pi_Zero2W/SYMPHONY.BNK` を使います（配布の SD カード一式に含まれています）。

### CD-ROM

CD イメージ（`.ISO` または `.CUE`）を CD-ROM ドライブに指定できます。

### 実フロッピードライブ（98FDD pHAT）

98FDD pHAT 基板を 40 ピンに重ねると、34 ピンでつないだ実ドライブ（2 台まで）を FDD1 / FDD2 として使えます。
基板が見つかると、FDD のイメージ選択の一覧に **物理FDD1 / 物理FDD2** が出ます。読み書き・フォーマットとも実ディスクに対して行います。

- ドライブの電源は外部から取ってください（GND は Pi と共通）。
- 2 台つなぐときは 2 台用のストレートケーブルを使い、ドライブ側のジャンパを別々の番号（DS0 と DS1 など）にしてください。
- **ツール → FDDリンク** で、実ドライブを PC（Windows）のエミュレータから使えます。PC 側では `win/fddlink/98pi_fddlink.exe` を動かします。
  エミュレータへの組み込み方は `win/fddlink/PROTOCOL.md` にあります。

---

## 2. 実行環境の作り方

1. microSD カードを FAT32 でフォーマットします（パーティションは 1 つ）。
2. [Releases](https://github.com/mochimochi-man/98Pi_Zero2W/releases) の `98Pi_Zero2W-1.3.6-sd.zip` を、カードのルートにそのまま展開します。
3. ディスクイメージ（`.NFD` `.D88` `.HDM` `.NHD` `.HDI` など）を、カードの `98Pi_Zero2W/` フォルダに入れます。

`98Pi_Zero2W/HDD.NHD` があれば、最初の起動でそれを HDD として使います。

---

## 3. 起動方法

SD カードを Raspberry Pi Zero 2 W に挿し、HDMI をつないで電源を入れると、内蔵の互換簡易 BIOS が起動します。

メニューの **ディスク** で FDD1 / FDD2 / HDD / CD-ROM にディスクイメージを指定し、**リセット** すると、
指定したディスクイメージをマウントして再起動します。

実機から吸い出した `BIOS.ROM` や `FONT.ROM` がある場合は、`98Pi_Zero2W/` に置いて
メニューの **システム** で指定してください。内蔵 ROM より優先されます。

電源を切るときは、メニューの **電源オフ** を使い、画面が消えてから電源を抜いてください。

---

## 4. 再ビルド方法

Linux（WSL を含む）で Buildroot 2026.02.3 を使います。

```sh
tar xf buildroot-2026.02.3.tar.xz
cd buildroot-2026.02.3
make O=$HOME/98pi_out BR2_EXTERNAL=/path/to/98Pi_Zero2W_1.3.6/os 98pi_zero2w_release_defconfig
make O=$HOME/98pi_out
```

SD カードに置くファイルは `$HOME/98pi_out/images/sdcard/` にできます。
`SYMPHONY.BNK` は `python3 tools/generate_symphony_bank.py --cache 取得先 --output 出力先` で作り、
SD カードの `98Pi_Zero2W/` に置きます（VSCO 2 Community Edition を取得します。NumPy と SciPy が必要です）。

本体だけを PC でビルドして試験するには:

```sh
cmake -S . -B build && cmake --build build && (cd build && ctest)
```

---

## 5. 留意事項

- 動作を確認しているのは Raspberry Pi Zero 2 W だけです。
- MIDI には対応していません。

---

## 6. ライセンス

内蔵の互換簡易 BIOS を含む本プログラム固有のライセンスは **MIT ライセンス**です。

ただし、SD カード一式には Linux など、GPL を含むそれぞれのライセンスのソフトウェアが入っています。
それらのソースコードは [Releases](https://github.com/mochimochi-man/98Pi_Zero2W/releases) の `98Pi_Zero2W-1.3.6-os-sources.zip` にあります。
詳細は **[LICENSE.jp.md](LICENSE.jp.md)**（日本語）または
**[LICENSE.md](LICENSE.md)**（英語・正式版）を参照してください。

---

Copyright 2026 mochimochi-man / X: [@MochimochimanEX](https://x.com/MochimochimanEX)
