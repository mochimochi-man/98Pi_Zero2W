# Symphony サンプルバンク（SYMPHONY.BNK）

FM Sound「Symphony」が SD カードから読む音源バンク。本体（約66MB）はこのフォルダには置かず、
下の手順で作って SD カードのルートに `SYMPHONY.BNK` として置く。

## 素材

- VSCO 2 Community Edition（Versilian Studios、収録 Sam Gossner & Simon Dalzell）
- https://github.com/sgossner/VSCO-2-CE 、コミット `440300901dfe9275fd84e0b7763af1f8443ae62e`
- ライセンスは CC0 1.0（パブリックドメイン）。再配布・改変に制限はない。本文は `LICENSE`。
- これ以外の素材は使っていない。使ったファイル・SHA-256・実測値は `SOURCES.json` にある。

## 加工内容

- モノラル化、44.1kHz 16bit、DC 除去、頭の無音を削除（アタックは残す）
- 持続音・ロール：録音のアタック約0.4秒のあと、録音の中で音量の揺れが最も小さい約2.5秒をループにする。
  継ぎ目は相互相関で選び、0.25秒の等パワークロスフェードで閉じる（平坦化はしない）。
- スピッカート／スタッカート（0.6秒）、ピチカート（1.2秒）、打楽器（楽器ごとの長さ）はワンショット、末尾30msフェード
- 各ゾーンは PCM のピークを 0.9 に正規化し、持続部（ワンショットは最初の0.3秒）を -20dBFS RMS に揃える係数を gain に記録
- root_hz は実測（音名から ±1半音で探索）。ティンパニは同じ太鼓の弱打の主音の近くで測る。打楽器は 100Hz 固定。

形式は `tools/generate_symphony_bank.py` の冒頭に書いてあります。

## 作り直し方

Python 3、NumPy、SciPy が要る（ffmpeg は不要）。素材は GitHub から必要な分だけ（約470MB）取得してキャッシュする。

```
python tools/generate_symphony_bank.py --cache <素材の置き場> --output <出力先>
python tools/check_symphony_bank.py <出力先>/SYMPHONY.BNK --render <確認用WAVの出力先>
```

既定のキャッシュは `~/.cache/98pi_symphony/src`、出力は `~/.cache/98pi_symphony/out`。
`--tree <JSON>` で取得済みの GitHub ツリー一覧を渡すと、一覧の取得を省ける。
