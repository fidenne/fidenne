<!-- SPDX-FileCopyrightText: 2026 The Aural Authors -->
<!-- SPDX-License-Identifier: LicenseRef-Fidenne-Freeware -->
<!-- Translated from README.md -->

<p align="center">
  <img src="/docs/user/images/fidenne-icon.png" width="128" height="128" alt="Fidenne アイコン">
</p>

<h1 align="center">Fidenne</h1>

<p align="center"><a href="README.md">한국어</a> | <a href="README.en.md">English</a> | 日本語</p>

<p align="center">
  Windows、macOS、Android で使える音楽アプリ（Android 版はテスト中）<br>
  <a href="https://github.com/fidenne/fidenne/tree/core">NAS・Ubuntu 向け Fidenne Core サーバーのソースコード</a>
</p>

<p align="center">
  <b>Windows 0.1.0-Beta パブリックベータ — <a href="https://github.com/fidenne/fidenne/releases">ダウンロード</a> · <a href="https://fidenne.github.io/fidenne/ja/windows.html">インストール・使い方ガイド</a></b><br>
  <b>Mac · パブリックベータ 1 · 0.8.8 — <a href="https://github.com/fidenne/fidenne/releases/tag/v0.8.8">ダウンロード</a> · <a href="https://fidenne.github.io/fidenne/ja/install.html">インストール・使い方ガイド</a></b>
</p>

<br>

<p align="center">
  <img src="/docs/user/images/fidenne-home.png" width="860" alt="Fidenne 音楽画面 — 再生中の曲、今日のリスニング、プレイリスト、下部の再生バー（アルバムアートワークはぼかし処理済み）">
</p>

<br>

## どんなアプリですか

Fidenne は Windows、macOS、Android で音楽を楽しめるアプリです。Windows と macOS では、再生中のアプリの音を DSP で整えて外付け DAC に送れます。
Apple Music · Spotify · YouTube Music など普段使っているアプリはそのまま使い、Fidenne で DSP と DAC に合った出力方式を選びます。
音楽は各サービスのアプリでそのまま再生されるため、再生回数のカウントや広告は各サービスの仕様通りであり、Fidenne が広告をブロックしたりスキップしたりすることはありません。

<br>

## プラットフォーム別の状況

| プラットフォーム | バージョン | 状況 | 必要なもの |
|---|---|---|---|
| Windows | 0.1.0-Beta | パブリックベータ（最初の版） | Windows 11（64ビット、x64）を推奨 |
| Mac | 0.8.8 | パブリックベータ 1 | Apple シリコンの Mac、macOS 15 以上 |
| iPhone · iPad (Fidenne Remote) | 0.8.1 | [無料 · App Store](https://apps.apple.com/jp/app/fidenne-remote/id6830150482) | Mac 用リモコン |
| Android (Fidenne Remote) | — | テスト中 | — |

Windows 版と Mac 版はバージョン番号を別々に付けています。Windows 版に先に入った機能（例：ストリーミングアプリ 1 つの音だけを受け取る）もあれば、Mac 版にしかない機能（Fidenne Inlet、Audio Unit、Safari 機能拡張など）もあります。各バージョンに含まれるものは[インストール・使い方ガイド](https://fidenne.github.io/fidenne/ja/)にあります。

<br>

## 音が通る経路

```
再生アプリ  →  Fidenne (EQ · Ostrum · クロスフィード · 出力変換)  →  自分の DAC
再生アプリ  →  Windows · macOS  →  自分の DAC                          (PCM Direct)
```

PCM Direct は、Fidenne が音を処理せず OS を経由して直接 DAC に送る方式です。
現在どの経路を通っているかは、アプリの Playback Chain で一目で確認できます。

<br>

## できること

- 出力方式を DAC に合わせて選びます — DSD(DoP) · PCM オーバーサンプリング(44.1 ~ 768 kHz) · PCM Direct。
- EQ · Ostrum · クロスフィードやフィルターを切り替えながら、すぐに聴き比べられます。
- 音が通る経路と適用中の処理を Playback Chain で確認します。
- 普段使っているサービスアプリを Fidenne から操作し、曲情報や歌詞を一緒に表示します（再生は各サービスアプリが行います）。
- **Windows** · **アプリの音だけ**では Spotify または Apple Music のデスクトップアプリの音を受け取ります。YouTube Music はブラウザ単位なので、Chrome や Edge のほかのタブの音も入ることがあります。 Fidenne 内の Apple Music は VB-Cable なしでも再生できます。ストリーミングに DSP を使うには、原音と処理後の音を分ける必要があります。使っていない出力機器があれば、何もインストールせずに **入出力** で **DSP 用の補助出力（聴かない機器）** に選ぶだけです。その機器につないだスピーカーの電源は切り、Windows ではミュートしないでください。空いている機器がなければ VB-Cable（無料）を使えます。分けられない場合、自動モードでは DSP なしで再生します。
- 音の録音は行いません。

<br>

## Windows 0.1.0-Beta

Windows 版の最初のパブリックベータです。含まれるものとこのバージョンにないものは、[リリースノート](https://github.com/fidenne/fidenne/releases/tag/windows-v0.1.0)と[Windows インストール・使い方ガイド](https://fidenne.github.io/fidenne/ja/windows.html)にあります。

## Mac 0.8.8 での変更点

**Windows で先行した機能を Mac にも**

Windows 版 0.2.0 で先に導入した機能の一部を Mac 版に移しました。別の機器の Fidenne Core にある音楽を Mac で再生できます。リモコンの操作応答と歌詞を待機中のカバー画像より優先し、EQ テーブルの編集処理も改善しました。 [変更点](https://github.com/fidenne/fidenne/releases/tag/v0.8.8)

## Mac 0.8.7 での変更点

- 歌詞タブで自分で合わせた行の時間が、時間のない歌詞にも適用されます。合わせた行は再生位置に合わせて強調され、押して移動できます。
- 日本語の歌詞のハングル発音の行を、聞こえるとおりに句のまとまりでつなげて表記します。
- コレクションの最初のお知らせが、どこから最初に開いても1回表示されます。見るまではApple Musicの再生が数えられず、**もう一度取り出す**・**最近知ったアーティスト**の棚がほとんど空だった問題が解消されます。
- 修正：Apple Musicで曲が切り替わるときの最初からのやり直しや約5秒の無音、歌詞シンクの−/+を素早く押すとアプリが止まる問題、再生中のジャケットに別の盤のものが出る問題、**リセット**のあともAutoEQのページが**適用済み**のままになる問題、曲情報タブに前の曲の人物が残る問題。

## Mac 0.8.6 での変更点

**部屋とコンボリューション**
- **DSP › クロスフィード・コンボリューション**のページが1ページになり、コンボリューションに部屋のカード4枚（**小さな部屋** · **スタジオ** · **リビング** · **コンサートホール**）と**オフ**があって、カードを押すとその部屋がすぐに聞こえます。部屋を選ぶとクロスフィードはオフになり、**クロスフィードをもう一度オンにする**で戻せます。お持ちのIRファイルは**自分のIRファイル**で使えます。
- 再生中にコンボリューションをオンにしたり、部屋やIRファイルを変えたりしても、エンジンを再起動せずに反映します。
- 新しいIRファイルを選ぶと、**ゲイン**がそのファイルの**提案値**に合わせられます。同じファイルを選び直したときは、自分で直した値を保ちます。

**画面とサービス**
- **動画の設定**（歯車） › **歌詞の背景**で**背景板**と**動画全体**から選びます。**動画全体**は文字の後ろの板の代わりに映像そのものを暗くします。
- コレクションのホームの**グループの提案**のタイルを押すと、「「…」グループを保存しました」と**表示**・**取り消す**・**閉じる**が出ます。
- ライブラリにない Apple Music のチャートの曲・アルバム・プレイリストを押すと、Musicでそのページを開いてお知らせします。
- コンボリューションの拒否の文と重複する警告、開始で止まった出力デバイスで停止が遅れる問題を直しました。

Mac 版の変更点の全体は[リリースページ](https://github.com/fidenne/fidenne/releases)にあります。

<br>

## 必要な環境

**Windows**
- **Windows 11（64ビット、x64）を推奨します**（正式にサポートするのは Windows 11 だけです）。Windows 10 でも動く場合はありますが、一部の機能が動かないことがあり、サポートしていません。
- 32ビット（x86）版と ARM PC 向けの版はありません。インストーラーは x64 版 Windows にだけインストールでき、ARM PC にはインストールできません。
- 外付け USB DAC をおすすめします。DSD は排他モードで DoP として送ります。

**Mac**
- Apple シリコン（M1 以降）の Mac と **macOS 15 以上**。Intel Mac では起動しません。
- **外付け DAC の使用をおすすめします。** USB で直接接続した有線 DAC は、Fidenne がデバイスを直接制御して音を処理・送信します。DSP（EQ · Ostrum · クロスフィード）と DSD · PCM 出力は、**エンジンが使用する PCM レート（44.1 ~ 768 kHz）のうち 1 つ以上に対応する 2 チャンネル DAC** で動作します。DSD は DoP をデコードできる DAC でのみ使用できます。
- 内蔵スピーカー · 3.5 mm 端子 · AirPods · HDMI にも Fidenne で処理した音を送れます。これらのデバイスでは macOS が最後にミキシングして出力するため、画面に「システムミキサー経由 · ビットパーフェクトではありません」と表示されます。4 · 8 チャンネルのオーディオインターフェースのように 2 チャンネルではないデバイスや、44.1 ~ 768 kHz のレートに 1 つも対応していないデバイスは、Fidenne の処理を通さず **PCM Direct** で再生します。

アプリはどちらのバージョンも無料です。

<br>

## インストール

**Windows 0.1.0-Beta**

Windows 11 のスマート アプリ コントロールがオンの場合、この署名のないインストーラーはブロックされ、インストールできません。現在、この環境はサポート対象外です。今後、署名付きインストーラーの配布を検討しています。

1. [リリース一覧](https://github.com/fidenne/fidenne/releases)から `Fidenne-0.1.0-Beta.15281-win-x64-distribution-setup.exe` をダウンロードします。

   35,575,322 バイト · SHA-256 `2f3ce64d60225bc0dc3f19c421bcd8a21f012f3bcb99d550a66f98ad56abe210`

2. このベータ版のインストーラーにはコード署名がないため、Windows SmartScreen の警告が表示されることがあります。公式リリースから入手したファイルであることを確認してから、**詳細情報 → 実行**を選んでください。
3. 管理者権限は不要です。インストール後はアプリ内で自動的にアップデートされ、インストールする前に確認します。

初めて再生する前に、DAC とアンプの音量を下げておいてください。詳しい手順とアンインストール後に残るデータは[Windows インストール・使い方ガイド](https://fidenne.github.io/fidenne/ja/windows.html)に、このベータ版の既知の問題は[既知の制限事項](/docs/user/ja/KNOWN_LIMITATIONS.md)の「Windows 0.1.0-Beta」の節にあります。

**Mac 0.8.8**

1. このリポジトリの[リリースページ](https://github.com/fidenne/fidenne/releases/tag/v0.8.8)から `.dmg` ファイルをダウンロードします。
2. `.dmg` を開き、Fidenne を **アプリケーション** フォルダにドラッグ＆ドロップします。ディスクイメージ内やダウンロードフォルダから直接開かないでください（Safari 機能拡張が表示されません）。
3. アプリケーションから Fidenne を開き、確認ダイアログが表示されたら **開く** をクリックします。
4. 初回設定ウィンドウの案内に従います。macOS がアクセス権を求めた場合は許可してください。

初めて再生する前に、DAC とアンプの音量を下げておいてください。手順ごとの説明は[インストール・使い方ガイド](/docs/user/ja/GUIDE.md)にあります。

<br>

## Fidenne が使用するもの

Apple · Spotify · Google とは関係のない個人が制作した無料アプリです。

- **Apple Music · Spotify** — 各アプリを Fidenne が代わりに操作します。Mac の Spotify の検索 · プレイリスト画面は Premium アカウントとユーザーが自分で作成した Spotify 開発者キーがある場合のみ使用する任意機能です。Mac 版は次のアップデートで Spotify アカウントの接続を削除します。Spotify の開発者規約の変更（2027 年 1 月適用）により、ほかのアプリが Spotify アカウントを通じて提供できる機能が狭まるためです。この画面の Spotify 項目はすべて **OPEN SPOTIFY** から Spotify で開けます。連携しなくても Spotify アプリの音はそのまま処理されます。Windows 版には Spotify アカウントの接続がなく、Spotify アプリで聴いている曲の音声処理 · 曲情報 · 歌詞はそのまま使えます。
- **YouTube Music** — ブラウザ機能拡張で連携する実験的機能です。ユーザーが開いたページの曲情報のみを読み取り、広告には関与しません。読み取った情報はこのコンピューターの Fidenne にのみ渡され、外部には送信されません。
- **歌詞 · ヘッドホン測定データ · 曲検索とチャート** — LRCLIB、squig.link、Apple の公開データをこのコンピューターに取得して使用します。著作権は各権利者および測定者に帰属します。
- **音声** — このコンピューターの内部でのみ処理されます。録音したり外部へ送信したりすることはありません。
- **アルバムアートワークと歌詞** — 通常のアートワークと歌詞の検索キャッシュは、最後に使用してから 30 日後に削除されます。Spotify のアートワークは取得日から 30 日間保持され、歌詞タブに保存した歌詞と翻訳は自分で削除するまで残ります。曲検索 · チャートの画像はメモリ上にのみ保持されます。

全体の一覧は[プライバシーポリシー](/PRIVACY.ja.md)にあります。

**ブラウザ機能拡張における情報の利用（限定的使用）** — Safari · Chrome · Edge の Fidenne 機能拡張が受け取る情報は、現在再生中の曲をこのコンピューターの Fidenne に通知し、ユーザーが押した操作コマンドを YouTube Music の画面へ伝える目的にのみ使用されます。販売したり、広告に使用したり、第三者に提供したりすることはありません。Safari 機能拡張は Fidenne アプリ内に同梱されており、Chrome 機能拡張による情報の取り扱いは Chrome ウェブストアのユーザーデータポリシー（限定的使用の要件を含む）に準拠しています。

<br>

## ヘルプ

- [インストール・使い方ガイド](/docs/user/ja/GUIDE.md) — インストールから使い方まで順番に解説。
- [取扱説明書](/docs/user/ja/MANUAL.md) · [トラブルシューティングガイド](/docs/user/ja/TROUBLESHOOTING.md) · [既知の制限事項](/docs/user/ja/KNOWN_LIMITATIONS.md)
- お問い合わせ: fidenne.support@gmail.com
- 権利・規約に関するお問い合わせ: fidenne.support+legal@gmail.com

## よくある質問

**ソースコードは公開されますか？**
いいえ。Fidenne は個人プロジェクトとして開発しており、アプリのソースコードは非公開です。アプリは引き続き無料で配布します。

**拡張機能を作成できる SDK はありますか？**
ストリーミングサービス用 SDK のプレビューを提供しています。NOTICE.txt と LICENSES を含む [SDK フォルダー](https://github.com/fidenne/fidenne/tree/main/sdk/service-extension)全体をコピーし、韓国語の[作成ガイド](https://github.com/fidenne/fidenne/blob/main/sdk/service-extension/GUIDE.ko.md)または [AI 用プロンプト](https://github.com/fidenne/fidenne/blob/main/sdk/service-extension/PROMPTS.ko.md)をご覧ください。SDK のライセンスは各ファイルまたは対応する .license ファイルの SPDX 表記で確認できます。アプリで使うには、この規格に対応した Windows 版 Fidenne 0.2.0 以降が必要です。このプレビューだけでは、対応版の配布状況や実際のサービスでのログイン・再生の可否は確認できません。

## イシュー

バグ報告やご提案はこのリポジトリの Issues で受け付けています。Issue に書きにくい内容はメール **fidenne.support@gmail.com** までお送りください。
セキュリティに関する問題は公開 Issue には書かず、`SECURITY.ja.md` に記載された方法でお知らせください。

ご報告の際は、アプリで作成したサポートファイル（Windows は **設定 › 診断・問題の報告**、Mac は **ヘルプ → 問題報告用の診断を作成…**。送信前に内容を確認できます）をメールに添付し、何が起きたかを 1 行だけ添えてください。サポートファイルは Issue にはアップロードしないでください。
**メールで送る** をクリックするとメールアプリが開き、別のメールクライアントを使う場合は **メールのひな形をコピー** で宛先 · 件名 · ひな形を貼り付けられます。アプリのバージョンと OS のバージョンはひな形とサポートファイルに自動で含まれます。 Windows ベータ版でもアプリから診断情報やご意見を送信できます。**設定 › 診断・問題の報告**の**問題を報告**で送る内容を確認し、**送信**を押したときだけ暗号化して開発者に送ります。問題の報告には診断バンドル（数値とコードによる記録で、曲名・ファイルパス・アカウントは含みません）とご記入の文章・返信先アドレスが、ご意見には文章と返信先アドレスだけが送られます。終了報告は、ミニダンプが残っていれば一緒に送り、送信前にウィンドウがお知らせします。保管サーバーでは開発者が受け取ると削除され、遅くとも 90 日後に削除されます。送りたくない場合は**送信**を押さなければよく、同じウィンドウの**メールなど、ほかの方法**でサポートファイルを作ってメールに添付することもできます。

<br>

<sub>Apple Music は Apple Inc.、Spotify は Spotify AB、YouTube Music は Google LLC の商標です。Fidenne は独立したアプリです。Spotify、Apple、YouTube との提携関係はなく、各社の承認も受けていません。各商標はそれぞれの所有者に帰属し、識別の目的にのみ使用しています。</sub>

<sub>無料で利用できる規約に従います — `LICENSE`。アプリに含まれるサードパーティ製コンポーネントは `THIRD_PARTY_NOTICES.md` に記載されています。</sub>
