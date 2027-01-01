<p align="center">
  <img src="Swiftmony/Assets.xcassets/AppIcon.appiconset/AppIcon.png" width="96" alt="">
</p>

<h1 align="center">Swiftmony</h1>

<p align="center">C++ 製の仮想カーネルとネイティブの SwiftUI で、iOS 上で HarmonyOS 7 を動かします。</p>

<p align="center">
  <a href="README.md">English</a> · <a href="README.zh.md">简体中文</a> · <strong>日本語</strong> · <a href="docs/building.md">ビルド手順</a>
</p>

Swiftmony は [Droidmony](https://github.com/NarYuki/Droidmony) を iOS に移植する実験的なプロジェクトです。マシン全体を仮想化せずに、HarmonyOS ファームウェア内の ARM64 プログラムを端末上で実行します。初期設定ガイドやシステム画面は HarmonyOS 自身が描画します。

<p align="center">
  <a href="docs/screenshots/setup.png"><img src="docs/screenshots/setup.png" width="23%" alt="HarmonyOS 7 の初期設定"></a>
  <a href="docs/screenshots/desktop.png"><img src="docs/screenshots/desktop.png" width="23%" alt="HarmonyOS のホーム画面"></a>
  <a href="docs/screenshots/settings.png"><img src="docs/screenshots/settings.png" width="23%" alt="HarmonyOS の設定"></a>
  <a href="docs/screenshots/keyboard.png"><img src="docs/screenshots/keyboard.png" width="23%" alt="HarmonyOS の設定画面で iOS キーボードを使ってピンインを入力"></a>
</p>

## 主な機能

- **コンテナ管理**。ファームウェアをダウンロードするか、手元の ZIP ファイルを読み込めます。コンテナごとに `/data` を暗号化して保存し、鍵は iOS のキーチェーンで管理します。
- **HarmonyOS の起動**。起動状況を確認し、全画面表示に切り替えられます。マルチタッチのほか、戻る、ホーム、電源、音量の各ボタンが使えます。
- **キーボードとポインタ**。ツールバーから iOS 標準のキーボードを開くか、外付けキーボードを接続します。中国語はピンインを入力し、HarmonyOS 側で変換候補を選べます。マウスやトラックパッドでのポインタ移動、クリック、スクロールにも対応しています。
- **グラフィックスと動画**。EGL と OpenGL ES を介して画面を描画し、VideoToolbox で H.264 と HEVC の動画をデコードします。利用可能な場合はハードウェアアクセラレーションを使います。
- **サウンド**。HarmonyOS のオーディオドライバから Core Audio に PCM 音声を送ります。コンテナの起動前に音声出力を切り替えられます。
- **仮想イーサネット**。ネットワークを有効にすると、仮想インターフェイス `eth0` 経由で DHCP、DNS、インターネットへの IPv4 通信を利用できます。
- **端末との連携**。HarmonyOS に iOS の時刻、バッテリー残量、充電状態を反映します。オーバーレイにはフレームレート、命令実行速度、メモリ使用量が表示されます。実行状況の画面では IP アドレス、通信量、転送速度を確認できます。
- **システムツール**。ファームウェア付属のシェルやコマンドを実行し、SwiftUI の画面で起動状況の確認やログの共有ができます。

## 仕組み

[ARM64 ランタイム](Swiftmony/Runtime/Arm64) が読み取り専用のシステムイメージからユーザー空間のプログラムを読み込みます。命令はインタープリタで実行し、iOS が許可する環境では JIT コンパイルも使います。[仮想カーネル](Swiftmony/Runtime/Kernel) は Linux のシステムコール、プロセスとスレッドのスケジューリング、メモリ管理、Binder によるプロセス間通信を担います。

[ゲスト側のドライバ](Drivers) が HarmonyOS と [iOS 側の画面・動画・入力処理](Swiftmony/Runtime/Devices) をつなぎます。Core Animation が HarmonyOS の合成したフレームを表示し、UIKit がタッチイベントをゲストに転送します。Apple シリコン搭載の Mac では、[シミュレータで Metal を有効にする](docs/building.md#enable-metal-in-simulator)と、ゲストの GLES コマンドを GPU で実行できます。

## 謝辞とライセンス

Swiftmony は [Droidmony](https://github.com/NarYuki/Droidmony)、[arm64emu-user](https://github.com/sylirre/arm64emu-user)、[OpenHarmony](https://github.com/openharmony) を基に開発された独立プロジェクトです。ファームウェアは各自でご用意ください。

Swiftmony のライセンスは [GNU AGPL v3.0](LICENSE) です。各コンポーネントの出典とライセンスは[サードパーティに関する表記](Swiftmony/Licenses/Projects.txt)をご覧ください。
