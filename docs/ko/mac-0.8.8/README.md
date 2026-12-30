# <img src="../../img/icon.png" width="32" height="32" alt=""> Fidenne 0.8.8 for Mac

## Windows에서 먼저 선보인 기능을 이제 Mac에서도

Windows용 Fidenne 0.2.0에서 선보인 기능 중 일부를 Mac으로 옮겼습니다. 가장 큰 변화는 **Fidenne Core 연결**입니다. 음악 파일은 다른 컴퓨터에 그대로 두고, Mac에서 앨범을 골라 EQ와 DSP로 소리를 조절한 뒤 스피커나 DAC로 들을 수 있습니다.

[Mac용 0.8.8 다운로드](https://github.com/fidenne/fidenne/releases/download/v0.8.8/Fidenne-0.8.8.dmg) · [릴리스 노트](https://github.com/fidenne/fidenne/releases/tag/v0.8.8) · [Buy Me a Coffee](https://buymeacoffee.com/fidenne)

Apple 실리콘 Mac과 macOS 15 이상이 필요합니다. 이미 사용 중이라면 **Fidenne → 업데이트 확인…**을 선택하세요. 업데이트 후 **설정 → 일반**에서 버전을 확인할 수 있습니다.

![가상 앨범을 넣어 촬영한 Fidenne 0.8.8의 Mac 홈 화면](captures/home-overview.png)

## 다른 컴퓨터의 음악을 Mac에서 듣기

1. 음악을 보관한 컴퓨터에서 Fidenne Core를 실행하세요. 음악 폴더의 곡이 목록에 보이는지, 두 컴퓨터가 같은 네트워크에 있는지 확인하세요.
2. Mac에서 **라이브러리 → 홈**을 여세요. **이어 듣기** 바로 아래 **Core 보관함 연결** 행 오른쪽에 있는 **＋ Core 주소 추가…**를 누르세요. **설정 → 서비스 · 개인정보 → Core 연결…**에서도 시작할 수 있습니다.

   ![연결 전 라이브러리 홈에서 Core 보관함 연결 행과 오른쪽의 Core 주소 추가 버튼이 보이는 화면](captures/core-connect.png)

3. **찾은 Core**에서 기기를 고르세요. 처음 연결한다면 **연결하기**를 누른 뒤 서버에 표시된 등록 코드를 입력하세요. 이미 관리자가 있는 Core라면 연결을 요청하고 승인을 받으세요.
4. 등록한 Core를 열고 앨범에서 곡을 선택하세요. **설정 → 입출력**에서 Mac에 연결한 스피커나 DAC를 고르세요.

**기기를 찾을 수 없으면** 다시 찾기를 누르거나 **주소 직접 입력**에서 서버의 주소와 포트를 입력하세요. 곡 목록이 비어 있다면 **설정 → 서비스 · 개인정보**에서 해당 Core의 **새로 읽기**를 누르세요.

**어디서 소리가 나나요?** Windows에 둔 음악을 Mac에서 재생하면 Mac의 출력 장치에서 소리가 납니다. 휴대폰으로 이 Mac을 조작할 때도 같습니다. Mac의 음악 폴더를 다른 컴퓨터에 공유하려면 Mac에서 별도 Core 서버를 실행해야 합니다.

## 리모컨과 EQ

**설정 → 서비스 · 개인정보 → iPhone · iPad 리모컨 허용**을 켜고 휴대폰에서 이 Mac을 선택하세요. 곡을 넘기면 전송 대기 중인 표지보다 조작 응답과 곡 정보, 가사를 먼저 보냅니다.

**DSP → EQ → 정밀 테이블**에서 밴드를 번호, 주파수, 게인 크기순으로 정렬할 수 있습니다. **선택만**을 켜면 조절하려는 밴드만 모아 볼 수 있습니다.

![주파수 응답 그래프와 선택한 밴드가 함께 보이는 EQ 정밀 테이블](captures/eq-table.png)

## 곡 정보와 가사

앨범과 곡 정보에서 라우드니스 범위(LRA)와 다이내믹 레인지(DR)를 확인할 수 있습니다. 가사 타이밍을 맞추려면 앨범 화면에서 가사 한 줄을 길게 눌러 **이 줄 싱크 조정…**을 고르세요. **가사 표시**에서는 원문, 발음, 번역의 크기와 순서, 표시 여부를 바꿀 수 있습니다.

## 재생과 출력

Apple Music과 Spotify를 오갈 때 다른 서비스의 검색 결과에서 곡을 선택하면 선택한 곡으로 새 재생을 시작합니다. 재생 중 출력 방식이나 DSD 필터를 바꿀 때 기본 출력 장치를 찾지 못해 멈추던 문제도 수정했습니다.

<p align="center"><img src="captures/io-settings.png" width="720" alt="Mac에서 스피커와 DAC, 출력 방식을 선택하는 입출력 설정"></p>

[Mac 설치 안내](https://fidenne.github.io/fidenne/ko/install.html) · [사용 도움말](https://fidenne.github.io/fidenne/ko/help.html) · [Buy Me a Coffee](https://buymeacoffee.com/fidenne)
