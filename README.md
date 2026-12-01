# FPS-Multiplayer-Sample-Server

포트폴리오용 3D 멀티플레이어 FPS 게임의 **C++ 게임 서버**입니다.
클라이언트(Unity 6)는 별도 저장소 [`FPS-Multiplayer-Sample`](https://github.com/niji-k/FPS-Multiplayer-Sample)에 있습니다.

| 관련 저장소 | 내용 |
|---|---|
| [FPS-Multiplayer-Sample](https://github.com/niji-k/FPS-Multiplayer-Sample) | Unity 클라이언트 |
| [FPS-Multiplayer-Sample-Claude](https://github.com/niji-k/FPS-Multiplayer-Sample-Claude) | Claude Code와 함께 개발하며 사용한 운영 문서, 개발 중 문제와 해결, 주요 결정 |

서버는 ZeroMQ 소켓 두 개(ROUTER, PUB)로 클라이언트와 통신하고, 패킷은 Google Protocol Buffers로 직렬화합니다.
로비(방) 관리, 채팅, 매치 진행, 서버 권한 전투 판정, MySQL 기반 계정 인증을 담당합니다.

## 개발 기간

**2026-11-21 ~ 2026-12-01** (약 11일)

| 날짜 | 커밋 | 내용 |
|---|---|---|
| 2026-11-21 | `3656808` ~ `9d95507` | 프로젝트 생성, ZeroMQ 소켓 골격 |
| 2026-11-24 | `bcde766` Add packet communication | Protobuf 도입, 패킷 봉투(Envelope), 디스패처, 방 관리 |
| 2026-11-25 | `5a7ff90` Chatting | 방 채팅, 접속 끊김 감지, 설정 파일, 테스트 클라이언트 |
| 2026-11-26 | `3fde894` Implement main gameplay, `f7e1341` Manual respawn | 매치 루프, 서버 측 게임플레이, 맵 파일, 수동 리스폰 |
| 2026-11-27 | `ed5caa3` small logic change, `eafdff7` Logs refactored | 매치 상태 타임스탬프, 로거 |
| 2026-12-01 | `2ed1fe5` User accounts | MySQL 계정, 회원가입/로그인/로그아웃, 중복 로그인 처리 |

## 구현된 기능

### 네트워크 / 패킷
- ZeroMQ **ROUTER**(요청·응답) + **PUB**(브로드캐스트) 소켓. 10000–19999 중 비어 있는 첫 포트에 PUB, 그다음 빈 포트에 ROUTER를 바인드합니다.
- 모든 패킷은 하나의 Protobuf `Envelope` 메시지로 감싸며, `oneof` 필드 번호가 곧 패킷 타입 ID입니다.
- 봉투 수준 오류 처리: 파싱 실패, 알 수 없는 타입, `request_id` 0, 미인증 요청.

### 계정 / 인증
- 회원가입(ID, 비밀번호, 닉네임), 로그인, 로그아웃.
- 비밀번호는 **PBKDF2-HMAC-SHA256**(Windows CNG, 16바이트 솔트, 100,000회 반복)으로 해시해 MySQL에 저장합니다.
- 해싱과 DB 호출은 별도 **인증 워커 스레드**에서 처리해 게임 틱 루프를 막지 않습니다.
- DB 접근은 **prepared statement만** 사용합니다(SQL 문자열 조합 없음).
- 이미 접속 중인 계정으로 다시 로그인하면 기존 세션을 끊을지 묻고(`AUTH_ALREADY_ONLINE`), 동의 시 기존 세션에 `ResKickedPush`를 보내고 로그아웃시킵니다.
- 로그인 전에는 ping/회원가입/로그인만 허용합니다. 게임 안에서는 로그인 ID가 아닌 닉네임만 노출합니다.
- DB 연결 실패 시에도 서버는 계속 동작하며, 인증 요청에는 `AUTH_UNAVAILABLE`로 응답하고 2초마다 재연결을 시도합니다.

### 로비(방)
- 방 목록 조회, 생성, 입장, 퇴장, 관전자/플레이어 전환 및 캐릭터 선택.
- 방 목록이 바뀌면 전역 토픽으로 전체 목록을 푸시합니다. 마지막 인원이 나가면 방이 삭제됩니다.
- 10초 동안 아무 메시지도 없는 세션은 퇴장 처리합니다(클라이언트는 2초마다 ping).

### 채팅
- 방 단위 채팅, 1–200바이트(UTF-8), 제어 문자 치환.
- 슬라이딩 윈도 도배 방지(기본 5초에 5개), 최근 메시지 기록(기본 20개)을 입장 시 전달합니다.

### 매치 / 게임플레이
- 방마다 **STARTING → ONGOING → FINISHED → STARTING** 매치 루프(기본 15초 / 180초 / 10초).
- 30Hz 틱, 20Hz 스냅샷 푸시.
- **이동은 클라이언트 권한 + 서버 검증**(속도, 경계, 시퀀스), **전투는 서버 권한**(탄환 비행, 충돌, HP, 탄약, 재장전, 사망).
- 탄환은 느린 구체로 서버에서 시뮬레이션하며, 회전된 박스(맵)와 캡슐(플레이어)에 대해 스윕 충돌을 검사합니다.
- 캐릭터 3종(Capsule, Cube, Cone), 스탯은 설정 파일에서 조정합니다.
- 수동 리스폰(리스폰 지점은 살아 있는 적에게서 가장 먼 곳), 사망 시 적용되는 역할·캐릭터 변경 예약.
- 매치 종료 시 킬/데스 기준 결과 목록.
- 맵은 텍스트 파일(`config/arena.map`)로 정의하며 클라이언트와 같은 파일을 공유합니다.

### 기타
- `server.cfg` 설정 파일(채팅 제한, 매치 시간, 캐릭터 스탯, 틱 레이트, 로그, DB 등).
- 레벨/타임스탬프/모듈 태그가 붙는 자체 로거(콘솔 + 선택적 파일 출력). 클라이언트 문자열의 제어 문자를 제거해 로그 위조를 막습니다.
- 엔드투엔드 테스트 클라이언트(`tools/testclient/`, 약 350개 검사).

### 아직 구현되지 않은 것
- 랭킹(점수 저장 및 조회).
- 전송 암호화. 비밀번호가 평문 TCP로 전송되는 것은 알려진 위험으로 남겨 두었습니다.
- 부하 테스트.

## 기술 스택

| 항목 | 기술 | 버전 |
|---|---|---|
| 언어 | C++ | C++14 |
| 빌드 도구 | Visual Studio 2026 Community (MSBuild, MSVC) | 툴셋 v145, x64 Debug / Release |
| 패키지 관리 | vcpkg (Visual Studio 내장, manifest 모드) | |
| 네트워크 | ZeroMQ (`zeromq`, `cppzmq`) | 4.3.5 / 4.11.0 |
| 직렬화 | Google Protocol Buffers (proto3) | 3.21.12 (C++14 지원 버전으로 고정) |
| 데이터베이스 | MySQL Server (InnoDB, `utf8mb4`) | 8.0.46 |
| DB 클라이언트 | libmysql (C API), 저장소에 포함 | 8.0.46 |
| 비밀번호 해싱 | Windows CNG (`bcrypt.lib`) | OS 내장 |
| 로그, 설정, 맵, 충돌 | 표준 라이브러리만으로 직접 구현 | |
| OS | Windows 11 x64 | |

## 빌드 및 실행

### 준비물
- Windows 10/11 x64
- Visual Studio 2026 Community (C++ 데스크톱 개발 워크로드, vcpkg 포함)
- MySQL Server 8.0 (localhost:3306)

> 저장소 경로, `TEMP`, `TMP`에 한글 등 비ASCII 문자가 있으면 MSVC D8050 오류가 날 수 있습니다.

### 1. 데이터베이스 준비
```powershell
mysql -u root -p < db\schema.sql        # 게임용 DB `fps`
mysql -u root -p < db\test_schema.sql   # 테스트용 DB `fps_test` (테스트 클라이언트를 돌릴 때만)
```
서버 계정에는 `accounts` 테이블의 SELECT, INSERT, UPDATE 권한만 있으면 됩니다.

### 2. DB 접속 정보 설정
`config/db.local.cfg.example`을 `config/db.local.cfg`로 복사한 뒤 `db.user`, `db.password`를 채웁니다.
이 파일은 git에서 제외되며, 빌드 시 실행 파일 옆으로 복사됩니다.

### 3. 빌드
Visual Studio에서 `FPS-Multiplayer-Sample-Server.slnx`를 열고 x64 Debug/Release로 빌드하거나, 저장소 루트에서 다음을 실행합니다.
```powershell
& "C:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\MSBuild.exe" FPS-Multiplayer-Sample-Server.slnx /p:Configuration=Debug /p:Platform=x64 /m /v:minimal
```
- 첫 빌드 때 vcpkg가 ZeroMQ와 Protobuf를 설치합니다.
- 빌드 중 `proto/*.proto`에서 C++ 코드가 `x64/<Config>/proto/`로 생성됩니다.
- `server.cfg`, `arena.map`, `mysql/`의 DLL(`libmysql.dll`, `libcrypto-3-x64.dll`, `libssl-3-x64.dll`), (있으면) `db.local.cfg`가 실행 파일 옆으로 복사됩니다.

### 4. 실행
```powershell
.\x64\Debug\FPS-Multiplayer-Sample-Server.exe
```
- 옵션: `--config <경로>`(설정 파일), `--db-name <이름>`(DB 이름 덮어쓰기).
- 시작 로그의 `PUB    bound on tcp://*:<port>`, `ROUTER bound on tcp://*:<port>` 줄에서 실제 포트를 확인합니다. 기본은 10000 / 10001이며, 클라이언트도 이 값을 기본으로 사용합니다.

### 5. 테스트 클라이언트
```powershell
tools\testclient\build.bat                                  # 서버 Debug 빌드 후에 실행
.\x64\Debug\FPS-Multiplayer-Sample-Server.exe --db-name fps_test
tools\testclient\test_client.exe 10000 10001                 # 기본 전체 검사
```
- `--match match.cfg`: 짧은 매치 설정(`--config tools\testclient\match.cfg`로 띄운 서버 대상)으로 게임플레이 검사.
- `--limits 2 2000 3`: `--config tools\testclient\limits.cfg`로 띄운 서버 대상 채팅 제한 검사.
- `--parser`: 서버 없이 설정/맵/충돌/계정 규칙/PBKDF2 오프라인 검사만 실행.
- 종료 코드 0이면 통과입니다.

## 서버 구조

### 디렉터리
```
FPS-Multiplayer-Sample-Server/
├─ FPS-Multiplayer-Sample-Server.slnx
├─ proto/                     패킷 스키마 (서버/클라이언트 공용, 이 저장소가 원본)
│  ├─ envelope.proto          Envelope, ErrorCode, ping
│  ├─ auth.proto              회원가입 / 로그인 / 로그아웃 / 강제 종료
│  ├─ room.proto              방 목록 / 생성 / 입장 / 퇴장 / 로비 상태
│  ├─ chat.proto              채팅
│  ├─ match.proto             매치 단계, 결과
│  └─ gameplay.proto          이동, 사격, 재장전, 리스폰, 스냅샷, 탄환, 피격, 사망
├─ config/
│  ├─ server.cfg              설정 예시 (기본값, 주석 포함)
│  ├─ arena.map               맵 (클라이언트와 공유)
│  └─ db.local.cfg.example    DB 접속 정보 템플릿
├─ db/schema.sql, test_schema.sql
├─ tools/testclient/          엔드투엔드 테스트 클라이언트
└─ FPS-Multiplayer-Sample-Server/
   ├─ main.cpp                설정·맵 로드, 소켓 바인드, poll 루프, 게임 틱, 유휴 세션 정리
   ├─ Dispatcher.*            Envelope 파싱, 타입별 분기, 봉투 오류, ping
   ├─ Transport.*             ROUTER 응답 / PUB 푸시 (토픽 "R%08x")
   ├─ RoomManager.*           세션, 방, 로비 상태, 채팅, 푸시; Game으로 전달
   ├─ RoomManagerAuth.cpp     회원가입 / 로그인 / 로그아웃 / 강제 종료, 인증 결과 적용
   ├─ AuthWorker.*            해싱 + MySQL 전용 워커 스레드, 작업/결과 큐
   ├─ Database.*              libmysql 래퍼, prepared statement, 재연결
   ├─ Password.*              PBKDF2, 솔트, 상수 시간 비교
   ├─ AuthRules.*             ID / 비밀번호 / 닉네임 규칙
   ├─ Text.*                  문자열 정리, UTF-8 검사
   ├─ Room.h                  방 / 멤버 / 캐릭터 상태
   ├─ Game.*                  매치 루프, 스폰, 입력 검증, 탄약, 피해, 사망, 스냅샷
   ├─ Bullets.*               탄환 비행·수명·충돌 결과
   ├─ Collision.*             스윕 구체 vs 회전 박스 / 캡슐
   ├─ Map.*                   맵 파일 파서
   ├─ Geometry.h              벡터, Unity식 yaw/pitch 회전
   ├─ Chat.*                  채팅 정리, 슬라이딩 윈도 도배 방지
   ├─ Config.*                server.cfg 파서
   ├─ Clock.h                 벽시계 / 단조 시계
   ├─ Log.*                   로거
   ├─ mysql.h 외                MySQL 8.0.46 클라이언트 헤더
   └─ mysql/                   libmysql.lib, libmysql.dll, libcrypto-3-x64.dll, libssl-3-x64.dll
```

### 스레드 구조
- **메인(게임) 스레드**: 모든 게임 상태를 소유합니다. 다음 틱까지 ROUTER를 poll하며 메시지를 처리하고, 인증 결과를 적용하고, 틱마다 매치 단계·재장전·탄환·스냅샷을 갱신하고, 1초에 한 번 이상 유휴 세션을 정리합니다.
- **인증 워커 스레드**: PBKDF2 해싱과 모든 MySQL 호출을 처리합니다. 메인 스레드와는 뮤텍스로 보호되는 작업/결과 큐(최대 256개)로만 데이터를 주고받습니다.

```
           ┌────────────── 메인 스레드 ───────────────┐
 ROUTER ──▶│ Dispatcher ─▶ RoomManager ─▶ Game        │──▶ Transport ─▶ ROUTER (응답) / PUB (푸시)
           │                 │   ▲                     │
           └─────────────────┼───┼─────────────────────┘
                       작업 큐 ▼   │ 결과 큐
                         AuthWorker 스레드 ── MySQL
```

### 패킷 송수신

#### 소켓 구성
| 서버 소켓 | 클라이언트 소켓 | 방향 | 패킷 |
|---|---|---|---|
| ROUTER | DEALER | 클라이언트 → 서버, 그리고 응답 | `req_*` 수신, `res_*` 응답 |
| PUB | SUB | 서버 → 클라이언트 | `*_push` (토픽 = 방 ID) |

PUB 소켓은 수신을 할 수 없기 때문에 요청은 별도의 ROUTER 소켓으로 받습니다.
`ResKickedPush`처럼 특정 연결 하나에만 보내야 하는 푸시는 PUB가 아니라 ROUTER로 보냅니다.

#### 프레임
| 경로 | 프레임 |
|---|---|
| 클라이언트 DEALER → 서버 ROUTER | `[Envelope]` (ROUTER에서는 `[routing id][Envelope]`로 보임) |
| 서버 ROUTER → 클라이언트 DEALER | `[routing id][Envelope]` (DEALER에서는 `[Envelope]`) |
| 서버 PUB → 클라이언트 SUB | `[topic][Envelope]` |

- **토픽**: `"R"` + 방 ID 8자리 16진수 (예: 방 42 → `R0000002a`). 고정 길이라서 `R1`이 `R12`에 접두사로 일치하는 문제가 없습니다. `R00000000`은 전역 토픽(방 목록 갱신)입니다.
- 클라이언트는 방에 입장하기 **전에** 해당 방 토픽을 구독합니다. PUB/SUB는 구독 전에 보낸 메시지를 버리기 때문입니다.

#### Envelope
```proto
message Envelope {
  uint32    request_id = 1;  // req_*: 클라이언트가 지정(0 아님). res_*: 그대로 돌려줌. *_push: 0
  ErrorCode error      = 2;  // 봉투 수준 오류만. 기능 결과는 각 res_*의 result 필드
  oneof payload { ReqPing req_ping = 16; ResPing res_ping = 17; ... }
}
```
- **타입 ID = `oneof` 필드 번호.** 한 번의 파싱으로 타입과 내용을 얻고, 생성 코드의 case enum으로 `switch` 분기합니다.
- 필드 번호 대역: 1–15 헤더, 16–99 시스템·인증, 100–199 방, 200–299 채팅, 300–399 매치, 400–499 게임플레이, 500–599 랭킹(예약).
- `ReqMove`, `ReqFire`, `ReqReload`, `ReqRespawn`(400–403)은 응답이 없는 fire-and-forget 패킷이며, 잘못된 경우 조용히 버립니다.

#### 서버의 처리 순서
1. `main`의 poll 루프가 ROUTER에서 `[routing id][Envelope]`를 받습니다.
2. `Dispatcher::OnMessage`가 송신자의 마지막 수신 시각을 갱신하고 Envelope를 파싱합니다.
   파싱 실패 → `ERROR_MALFORMED`, 알 수 없는 타입 → `ERROR_UNKNOWN_TYPE`, 게임플레이 입력은 바로 `Game`으로, `request_id` 0 → `ERROR_BAD_REQUEST`, 미로그인 → `ERROR_NOT_AUTHENTICATED`.
3. `RoomManager`(인증은 `AuthWorker`를 거쳐) 또는 `Game`이 요청을 처리합니다.
4. 응답은 `Transport::Reply`로 ROUTER를 통해 요청자에게, 상태 변화는 `Transport::Publish`로 PUB를 통해 방 토픽 구독자 전원에게 보냅니다.
   ROUTER는 `ZMQ_ROUTER_MANDATORY` + `dontwait`로 보내므로, 끊긴 클라이언트에 대한 응답은 로그만 남기고 버립니다(루프가 막히지 않음).

#### 주요 패킷
| 분류 | 요청 → 응답 | 발생 푸시 |
|---|---|---|
| 인증 | `ReqRegister`, `ReqLogin`, `ReqLogout` | `ResKickedPush` (ROUTER) |
| 방 | `ReqRoomList`, `ReqCreateRoom`, `ReqJoinRoom`, `ReqLeaveRoom`, `ReqSetLobbyState` | `ResEnterRoomPush`, `ResLeaveRoomPush`, `ResLobbyStatePush`, `ResRoomListPush`(전역) |
| 채팅 | `ReqChat` | `ResChatPush` |
| 매치 | — | `ResMatchStatePush` |
| 게임플레이 | `ReqMove`, `ReqFire`, `ReqReload`, `ReqRespawn` (응답 없음) | `ResSnapshotPush`, `ResSpawnPush`, `ResBulletPush`, `ResHitPush`, `ResDeathPush` |

### 스키마 변경 절차
`.proto` 파일의 원본은 이 저장소입니다. 수정 후 서버를 빌드하면 C++ 코드가 다시 생성되고, 클라이언트 저장소에서 `Tools/GenerateProto.ps1`을 실행해 C# 코드를 다시 생성합니다. 서버와 클라이언트 모두 Protobuf 3.21.x를 사용해야 합니다.

## 라이선스
MIT License. `LICENSE` 파일을 참고하세요.
