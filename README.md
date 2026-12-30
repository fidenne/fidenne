<!-- SPDX-FileCopyrightText: 2026 The Aural Authors -->
<!-- SPDX-License-Identifier: LicenseRef-Fidenne-Freeware -->

<p align="center">
  <img src="/docs/user/images/fidenne-icon.png" width="128" height="128" alt="Fidenne 아이콘">
</p>

<h1 align="center">Fidenne</h1>

<p align="center">한국어 | <a href="README.en.md">English</a> | <a href="README.ja.md">日本語</a></p>

<p align="center">
  Windows, macOS, Android를 위한 멀티플랫폼 음악 앱 · Android는 테스트 중입니다.<br>
  <a href="https://github.com/fidenne/fidenne/tree/core">NAS와 Ubuntu용 Fidenne Core 서버 소스 코드</a>
</p>

<p align="center">
  <b>Windows 0.1.0-Beta 공개 베타 — <a href="https://github.com/fidenne/fidenne/releases">내려받기</a> · <a href="https://fidenne.github.io/fidenne/ko/windows.html">설치 · 사용 안내</a></b><br>
  <b>Mac · 공개 베타 1 · 0.8.8 — <a href="https://github.com/fidenne/fidenne/releases/tag/v0.8.8">내려받기</a> · <a href="https://fidenne.github.io/fidenne/ko/install.html">설치 · 사용 안내</a></b>
</p>

<br>

<p align="center">
  <img src="/docs/user/images/fidenne-home.png" width="860" alt="Fidenne 음악 화면 — 지금 듣는 곡, 오늘의 청취, 재생목록, 하단 재생 막대 (앨범 표지는 흐리게 처리)">
</p>

<br>

## 어떤 앱입니까

Fidenne은 Windows, macOS, Android에서 음악을 들을 수 있는 앱입니다. Windows와 macOS에서는 재생 앱의 소리를 DSP로 다듬어 외장 DAC로 보낼 수 있습니다.
Apple Music · Spotify · YouTube Music 등 듣던 앱은 그대로 쓰고, Fidenne 에서 DSP와 DAC 에 맞는 출력 방식을 고릅니다.
음악은 각 서비스의 앱에서 그대로 재생되므로 재생 횟수 집계와 광고는 각 서비스에서 그대로이며, Fidenne 은 광고를 막거나 건너뛰지 않습니다.

<br>

## 플랫폼별 상태

| 플랫폼 | 판 | 상태 | 필요한 것 |
|---|---|---|---|
| Windows | 0.1.0-Beta | 공개 베타(첫 판) | Windows 11, 64비트(x64) 권장 |
| Mac | 0.8.8 | 공개 베타 1 | Apple 실리콘 Mac, macOS 15 이상 |
| iPhone · iPad (Fidenne Remote) | 0.8.1 | [무료 · App Store](https://apps.apple.com/kr/app/fidenne-remote/id6830150482) | Mac 리모컨 · [모바일 앱 안내](https://fidenne.github.io/fidenne/ko/mobile/) |
| Android (Fidenne Remote) | — | 테스트 중 | — |

Windows 판과 Mac 판은 판 번호를 따로 매깁니다. Windows 판에서 먼저 들어온 기능(예: 스트리밍 앱 하나의 소리만 받기)도 있고, Mac 판에만 있는 기능(Fidenne Inlet, Audio Unit, Safari 확장 등)도 있습니다. 판마다 들어 있는 것은 [설치 · 사용 안내](https://fidenne.github.io/fidenne/ko/)에 있습니다.

<br>

## 소리가 지나가는 길

```
재생 앱  →  Fidenne (EQ · Ostrum · 크로스피드 · 출력 변환)  →  내 DAC
재생 앱  →  Windows · macOS  →  내 DAC                          (PCM Direct)
```

PCM Direct 는 Fidenne 이 소리를 처리하지 않고 운영체제를 거쳐 곧바로 DAC 로 보내는 방식입니다.
지금 어떤 길로 가는지는 앱의 Playback Chain 에서 한눈에 볼 수 있습니다.

<br>

## 할 수 있는 것

- 출력 방식을 DAC 에 맞춰 고릅니다 — DSD(DoP) · PCM 오버샘플(44.1 ~ 768 kHz) · PCM Direct.
- EQ · Ostrum · 크로스피드와 필터를 바꾸면서 바로 들어 봅니다.
- 소리가 지나가는 길과 적용 중인 처리를 Playback Chain 에서 확인합니다.
- 듣던 서비스 앱을 Fidenne 에서 조작하고 곡 정보 · 가사를 함께 봅니다(재생은 각 서비스 앱이 합니다).
- **Windows** · **앱 소리만**은 Spotify 또는 Apple Music 데스크톱 앱의 소리를 받습니다. YouTube Music은 Chrome이나 Edge의 다른 탭 소리도 들어올 수 있습니다. Fidenne 안에서 Apple Music은 VB-Cable 없이도 재생됩니다. 스트리밍 소리에 DSP를 적용하려면 원음과 처리음을 분리해야 합니다. 남는 출력 장치가 있으면 아무것도 설치하지 않고 **입출력**에서 **DSP용 보조 출력 (듣지 않는 장치)**으로 고르면 됩니다. 그 장치에 연결된 스피커는 꺼 두고, Windows에서 음소거하지는 마세요. 남는 장치가 없으면 VB-Cable(무료)을 쓸 수 있습니다. 분리할 수 없으면 자동 모드에서 DSP 없이 재생합니다.
- 소리는 녹음하지 않습니다.

<br>

## Windows 0.1.0-Beta

Windows 판의 첫 공개 베타입니다. 들어 있는 것과 이 판에 없는 것은 [릴리스 노트](https://github.com/fidenne/fidenne/releases/tag/windows-v0.1.0)와 [Windows 설치 · 사용 안내](https://fidenne.github.io/fidenne/ko/windows.html)에 있습니다.

## Mac 0.8.8 에서 달라진 것

**Windows에서 먼저 선보인 기능을 이제 Mac에서도**

Windows용 Fidenne 0.2.0에서 선보인 기능 중 일부를 옮겼습니다. 다른 컴퓨터의 Core 보관함에서 Mac으로 음악을 받아 재생할 수 있습니다. 리모컨의 곡 전환 응답과 EQ 정밀 테이블 편집을 개선했습니다. [화면으로 보는 Mac 0.8.8 사용 안내](https://github.com/fidenne/fidenne/blob/main/docs/ko/mac-0.8.8/README.md) · [웹에서 보기](https://fidenne.github.io/fidenne/ko/mac-0.8.8/)

## Mac 0.8.7 에서 달라진 것

- 가사 탭에서 직접 맞춘 줄 시간이 시간 없는 가사에도 적용됩니다. 맞춘 줄은 재생 위치를 따라 강조되고 눌러서 이동할 수 있습니다.
- 일본어 가사의 한글 발음 줄을 소리 나는 대로 적고 구절 단위로 붙여 씁니다.
- 컬렉션 첫 안내가 어디서 처음 열든 한 번 나옵니다. 이 안내를 보기 전에는 Apple Music 재생이 세어지지 않아 **다시 꺼내기** · **새로 알게 된 아티스트** 선반이 거의 비어 있던 문제가 풀립니다.
- 고친 것: Apple Music에서 곡이 바뀔 때 다시 시작하거나 5초쯤 멈추던 문제, 가사 싱크 −/+ 를 빨리 누르면 앱이 멈추던 문제, 지금 재생 표지에 다른 판의 표지가 나오던 문제, **초기화** 뒤에도 AutoEQ 페이지가 **적용됨**으로 남던 문제, 곡 정보 탭에 앞 곡의 사람 정보가 남던 문제.

## Mac 0.8.6 에서 달라진 것

**방으로 듣기와 컨볼루션**
- **DSP › 크로스피드 · 컨볼루션** 페이지가 한 페이지가 되었고, 컨볼루션에 방 카드 넷(**작은 방** · **스튜디오** · **거실** · **콘서트 홀**)과 **끔**이 들어 있어 카드를 누르면 그 방이 바로 들립니다. 방을 고르면 크로스피드가 꺼지고, **크로스피드 다시 켜기**로 되돌립니다. 직접 가진 IR 파일은 **내 IR 파일**로 씁니다.
- 재생 중에 컨볼루션을 켜거나 방 · IR 파일을 바꿔도 엔진을 다시 시작하지 않고 바로 적용합니다.
- 새 IR 파일을 고르면 **게인**이 그 파일의 **제안값**으로 맞춰집니다. 같은 파일을 다시 고르면 직접 고친 값을 지킵니다.

**화면과 서비스**
- **영상 설정**(톱니) › **가사 배경**에서 **판**과 **영상 전체** 중에 고릅니다. **영상 전체**는 글자 뒤 판 대신 영상 자체를 어둡게 합니다.
- 컬렉션 홈의 **묶음 제안** 타일을 누르면 「○○ 묶음을 저장했습니다」와 함께 **보기** · **되돌리기** · **닫기**가 나옵니다.
- 보관함에 없는 Apple Music 차트 곡 · 앨범 · 재생목록을 누르면 Music에서 그 페이지를 열고 알려 줍니다.
- 컨볼루션의 거절 문장과 겹쳐 나오던 경고, 시작에 멈춘 출력 장치에서 정지가 늦던 문제를 고쳤습니다.

Mac 판의 바뀐 것 전체는 [릴리스 페이지](https://github.com/fidenne/fidenne/releases)에 있습니다.

<br>

## 필요한 것

**Windows**
- **Windows 11, 64비트(x64)를 권장합니다**(공식 지원은 Windows 11 뿐입니다). Windows 10 에서도 실행될 수는 있지만 일부 기능이 동작하지 않을 수 있고, 지원하지 않습니다.
- 32비트(x86) 판과 ARM PC 용 판은 없습니다. 설치 파일은 x64 Windows 에서만 설치되고, ARM PC 에서는 설치되지 않습니다.
- 외장 USB DAC 를 권합니다. DSD 는 전용 모드에서 DoP 로 보냅니다.

**Mac**
- Apple 실리콘(M1 이후) Mac 과 **macOS 15 이상**. Intel Mac 에서는 열리지 않습니다.
- **외장 DAC 를 권합니다.** USB 로 직접 연결한 유선 DAC 는 Fidenne 이 장치를 직접 잡아 소리를 처리해 보냅니다. DSP(EQ · Ostrum · 크로스피드)와 DSD · PCM 출력은 **엔진이 쓰는 PCM 레이트(44.1 ~ 768 kHz) 가운데 하나 이상을 받는 2 채널 DAC** 에서 돕니다. DSD 는 DoP 를 풀 수 있는 DAC 에서만 씁니다.
- 내장 스피커 · 3.5 mm 단자 · AirPods · HDMI 로도 Fidenne 이 처리한 소리를 보냅니다. 이 장치들은 macOS 가 마지막에 한 번 더 섞어 내보내므로 화면에 「시스템 믹서 경유 · 비트 퍼펙트 아님」라고 표시됩니다. 4 · 8 채널 오디오 인터페이스처럼 2 채널이 아닌 장치나, 44.1 ~ 768 kHz 레이트를 하나도 받지 않는 장치는 Fidenne 처리 없이 **PCM Direct** 로 듣습니다.

앱은 두 판 모두 무료입니다.

<br>

## 설치

**Windows 0.1.0-Beta**

Windows 11에서 스마트 앱 컨트롤이 켜져 있으면 서명 없는 이 설치 파일이 차단되어 설치할 수 없습니다. 현재 이 환경은 지원하지 않습니다. 향후 서명한 설치 파일 배포를 검토하고 있습니다.

1. [릴리스 목록](https://github.com/fidenne/fidenne/releases)에서 `Fidenne-0.1.0-Beta.15281-win-x64-distribution-setup.exe` 파일을 받습니다.

   35,575,322 바이트 · SHA-256 `2f3ce64d60225bc0dc3f19c421bcd8a21f012f3bcb99d550a66f98ad56abe210`

2. 이 베타 설치 파일은 코드 서명이 없어 Windows SmartScreen 경고가 뜰 수 있습니다. 공식 릴리스에서 받은 파일인지 확인한 뒤에만 **추가 정보 → 실행**을 선택하세요.
3. 관리자 권한은 필요 없습니다. 설치한 뒤에는 앱 안에서 자동으로 업데이트되며, 설치하기 전에 먼저 묻습니다.

처음 재생하기 전에 DAC 와 앰프의 음량을 낮춰 두세요. 자세한 순서와 제거할 때 남는 데이터는 [Windows 설치 · 사용 안내](https://fidenne.github.io/fidenne/ko/windows.html)에, 이 베타의 알려진 문제는 [알려진 한계](/docs/user/KNOWN_LIMITATIONS.md)의 「Windows 0.1.0-Beta」 절에 있습니다.

**Mac 0.8.8**

1. 이 저장소의 [릴리스 페이지](https://github.com/fidenne/fidenne/releases/tag/v0.8.8)에서 `.dmg` 파일을 받습니다.
2. `.dmg` 를 열고 Fidenne 을 **응용 프로그램** 폴더로 끌어 넣습니다. 디스크 이미지 안이나 다운로드 폴더에서 바로 열지 않습니다(Safari 확장이 보이지 않습니다).
3. 응용 프로그램에서 Fidenne 을 열고, 확인 창이 뜨면 **열기** 를 누릅니다.
4. 처음 설정 창의 안내를 따릅니다. macOS 가 권한을 물으면 허용합니다.

처음 재생하기 전에 DAC 와 앰프의 음량을 낮춰 두세요. 단계별 설명은 [설치 · 사용 가이드](/docs/user/GUIDE.md)에 있습니다.

<br>

## Fidenne 이 쓰는 것

Apple · Spotify · Google 과 관계없는 개인이 만든 무료 앱입니다.

- **Apple Music · Spotify** — 각 앱을 Fidenne 이 대신 조작합니다. Mac 의 Spotify 검색 · 재생목록 화면은 Premium 계정과 사용자가 직접 만든 Spotify 개발자 키가 있을 때만 쓰며, 선택 사항입니다. Mac 판은 다음 업데이트에서 Spotify 계정 연결을 뺍니다. Spotify의 개발자 약관이 바뀌면서(2027년 1월 적용) 다른 앱이 Spotify 계정으로 제공할 수 있는 기능이 줄어들기 때문입니다. 이 화면의 Spotify 항목은 모두 **OPEN SPOTIFY** 로 Spotify 에서 열 수 있습니다. 연결하지 않아도 Spotify 앱의 소리는 그대로 처리합니다. Windows 판에는 Spotify 계정 연결이 없고, Spotify 앱에서 듣는 곡의 소리 처리 · 곡 정보 · 가사는 그대로 쓸 수 있습니다.
- **YouTube Music** — 브라우저 확장으로 연결하는 실험 기능입니다. 사용자가 연 페이지의 곡 정보만 읽고, 광고는 건드리지 않습니다. 읽은 정보는 이 컴퓨터의 Fidenne 에만 전하고 다른 곳으로 보내지 않습니다.
- **가사 · 헤드폰 측정 · 곡 검색과 차트** — LRCLIB, squig.link, Apple 의 공개 자료를 이 컴퓨터로 받아 씁니다. 저작권은 각 권리자와 측정자에게 있습니다.
- **소리** — 이 컴퓨터 안에서만 처리합니다. 녹음하거나 밖으로 보내지 않습니다.
- **앨범 표지와 가사** — 일반 표지와 가사 조회 캐시는 마지막 사용 뒤 30일에 지웁니다. Spotify 표지는 받은 날부터 30일까지 두고, 가사 탭에 저장한 가사와 번역은 직접 지울 때까지 남습니다. 곡 검색 · 차트의 그림은 메모리에만 둡니다.

전체 목록은 [개인정보 처리 안내](/PRIVACY.md)에 있습니다.

**브라우저 확장의 정보 사용(제한적 사용)** — Safari · Chrome · Edge 의 Fidenne 확장이 받는 정보는 지금 재생 중인 곡을 이 컴퓨터의 Fidenne 에 알리고, 여러분이 누른 명령을 YouTube Music 화면에 전하는 일에만 씁니다. 팔거나 광고에 쓰거나 다른 사람에게 넘기지 않습니다. Safari 확장은 Fidenne 앱 안에 들어 있고, Chrome 확장의 정보 사용은 Chrome 웹 스토어 사용자 데이터 정책(제한적 사용 요건 포함)을 따릅니다.

<br>

## 도움

- [설치 · 사용 가이드](/docs/user/GUIDE.md) — 설치부터 쓰는 법까지 순서대로.
- [사용 설명서](/docs/user/MANUAL.md) · [문제 확인 가이드](/docs/user/TROUBLESHOOTING.md) · [알려진 한계](/docs/user/KNOWN_LIMITATIONS.md)
- 문의: fidenne.support@gmail.com
- 권리 · 약관 문의: fidenne.support+legal@gmail.com

## 자주 묻는 질문

**소스 코드를 공개합니까?**
아닙니다. Fidenne 은 개인 프로젝트로 만들고 있고, 앱의 소스는 공개하지 않습니다. 앱은 계속 무료로 배포합니다.

**확장을 만들 수 있는 SDK 가 있습니까?**
스트리밍 서비스 확장을 만드는 **SDK 미리보기**를 제공합니다.

**[한국어 제작 안내서](https://github.com/fidenne/fidenne/blob/main/sdk/service-extension/GUIDE.ko.md)** · **[AI에 붙여 넣을 한국어 요청문](https://github.com/fidenne/fidenne/blob/main/sdk/service-extension/PROMPTS.ko.md)**

1. [sdk/service-extension](https://github.com/fidenne/fidenne/tree/main/sdk/service-extension) 폴더 전체를 복사합니다. 폴더 안의 `NOTICE.txt`와 `LICENSES`도 함께 복사합니다.
2. Node.js 24.2 이상을 준비하고 복사한 폴더에서 안내서에 따라 `template/services/yours.js`를 편집합니다.
3. 직접 검토한 코드로 `node host-sim/index.mjs --manifest`를 실행한 뒤 `node host-sim/index.mjs`로 가상 데이터를 검사합니다.

앱에서 사용하려면 이 확장 규격을 지원하는 Windows용 Fidenne 0.2.0 이상의 호스트가 필요합니다. 미리보기만으로 호환 앱의 배포 여부나 실제 서비스 로그인·재생 동작을 확인할 수는 없습니다.

이 SDK 폴더의 파일에는 각 파일 또는 짝을 이루는 `.license` 파일에 적힌 SPDX 라이선스가 적용됩니다. [SDK 고지](https://github.com/fidenne/fidenne/blob/main/sdk/service-extension/NOTICE.txt)와 [라이선스 전문](https://github.com/fidenne/fidenne/tree/main/sdk/service-extension/LICENSES)을 확인해 주세요.

## 이슈

버그와 제안은 이 저장소의 이슈로 받습니다. 이슈로 쓰기 어려운 것은 메일 **fidenne.support@gmail.com** 으로 보내 주세요.
보안 문제는 공개 이슈에 쓰지 말고 `SECURITY.md` 의 방법으로 알려 주세요.

제보할 때는 앱에서 만든 지원 파일(Windows 는 **설정 › 진단 · 문제 알리기**, Mac 은 **도움말 → 문제 제보용 진단 만들기…**)(보내기 전에 내용을 보여 줍니다)을 메일에 붙이고 무슨 일이 있었는지 한 줄만 적어 주세요. 지원 파일은 이슈에 올리지 않습니다.
**메일로 보내기** 가 메일 앱을 열고, 다른 메일을 쓰면 **메일 양식 복사** 로 주소 · 제목 · 양식을 붙여 넣습니다. 앱 버전과 운영체제 버전은 양식과 지원 파일에 저절로 들어 있습니다. Windows 베타도 앱에서 진단과 의견을 보낼 수 있습니다. **설정 › 진단 · 문제 알리기**의 **문제 알리기**에서 보낼 내용을 확인하고 **보내기**를 누를 때만 개발자에게 암호화해 보냅니다. 문제 제보에는 진단 번들(숫자와 코드로 된 기록이며 곡 이름 · 파일 경로 · 계정은 없습니다)과 적은 글 · 답장 주소가, 의견에는 글과 답장 주소만 갑니다. 종료 보고는 미니덤프가 남아 있으면 함께 보내며, 보내기 전에 창이 알려 줍니다. 보관 서버에서는 개발자가 받아 가면 지워지고 늦어도 90일 뒤 지워집니다. 보내고 싶지 않으면 **보내기**를 누르지 않으면 되고, 같은 창의 **메일로 보내기 등 다른 방법**에서 지원 파일을 만들어 메일에 첨부할 수도 있습니다.

<br>

<sub>Apple Music은 Apple Inc.의, Spotify는 Spotify AB의, YouTube Music은 Google LLC의 상표입니다. Fidenne은 Spotify·Apple·YouTube와 제휴하거나 승인받지 않은 독립 앱입니다. 각 상표는 해당 소유자의 것이며 식별 목적으로만 씁니다.</sub>

<sub>무료로 쓸 수 있는 약관을 따릅니다 — `LICENSE`. 앱에 든 제3자 구성요소는 `THIRD_PARTY_NOTICES.md`에 있습니다.</sub>
