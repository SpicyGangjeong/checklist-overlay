# 체크리스트 오버레이

어떤 프로그램 위에나 떠 있는 작은 체크리스트 창입니다. Codex, Claude Code 같은 AI 에이전트가 목록을 보내고, 사람이 단축키로 표시하면, 에이전트가 결과를 읽어 갑니다. 특정 AI에 종속되지 않습니다.

- Windows 10(1703 이상), 11의 64비트용입니다. 설치할 것은 없습니다.
- 버튼을 눌러도 쓰던 프로그램의 포커스를 가져오지 않습니다. 메모를 쓸 때만 가져왔다가 돌려줍니다.

## 시작하기

1. `ChecklistOverlay.exe`를 옮기지 않을 폴더에 두고 실행합니다. 에이전트 설정에 이 경로가 들어갑니다.
2. 서명이 없는 파일이라 Windows 경고가 뜰 수 있습니다. `추가 정보`를 누르고 `실행`을 누릅니다.
3. 트레이 아이콘을 우클릭하고 `에이전트 연결`에서 쓰는 에이전트의 명령을 복사해 터미널에서 실행합니다.
4. 에이전트를 새로 시작하고 "체크리스트를 오버레이에 띄워 줘"라고 합니다.

앱이 꺼져 있어도 에이전트가 체크리스트 도구를 쓸 때 저절로 켜집니다. 세션을 열어 연결만 할 때는 켜지지 않습니다.

## 단축키

| 단축키 | 동작 |
|---|---|
| Alt+Shift+Z | 정상으로 표시하고 다음 항목 |
| Alt+Shift+X | 문제로 표시하고 다음 항목 |
| Alt+Shift+C | 건너뜀 |
| Alt+Shift+V | 되돌리기 (표시, 보관) |
| Alt+Shift+S | 고정과 조작 바꾸기 |

트레이 메뉴의 `단축키 바꾸기`에서 모두 바꿀 수 있습니다.

- **고정:** 클릭이 창을 통과해 뒤 프로그램으로 갑니다.
- **조작:** 버튼, 메모, 목록 전환, 붙여넣기, 결과 복사, 보관을 쓰고 제목 줄을 끌어 옮깁니다.
- **끄기:** 조작 상태에서 오른쪽 위 X를 누르거나 트레이 메뉴의 `종료`를 누릅니다. 표시한 내용은 저장되어 있습니다.
- **붙여넣기:** 채팅의 `- [ ] 할 일: 정상 기준` 목록을 복사한 뒤 누르면 목록이 됩니다. 에이전트 연결이 없어도 됩니다.

## 에이전트 연결

직접 설정하려면 아래처럼 적습니다. 경로는 실제 위치로 바꿉니다.

Codex (`~/.codex/config.toml`)

```toml
[mcp_servers.checklist]
command = 'C:\Tools\ChecklistOverlay.exe'
args = ["mcp-stdio"]
```

Claude Code와 다른 에이전트 (JSON)

```json
{"mcpServers": {"checklist": {"command": "C:\\Tools\\ChecklistOverlay.exe", "args": ["mcp-stdio"]}}}
```

HTTP로 바로 붙는 에이전트는 `http://127.0.0.1:47800/mcp`에 `Authorization: Bearer 토큰`을 보냅니다. 주소와 토큰은 트레이 메뉴에서 복사합니다. MCP는 2024-11-05부터 2026-07-28 규격까지 받습니다.

에이전트가 채팅 대신 오버레이를 쓰게 하려면 `AGENTS.md`나 `CLAUDE.md`에 이렇게 적습니다.

```
사람이 직접 확인할 체크리스트는 채팅에 쓰지 말고 checklist MCP의 checklist_create로 보낸다.
title에는 볼 곳이나 할 일, expect에는 정상일 때 보이는 것을 짧게 적고, ref에 확인할 커밋을 적는다.
사용자가 끝났다고 하면 checklist_get_results로 읽고 problem 항목부터 고친다.
수정이나 병합으로 이미 확인한 항목이 달라졌으면 checklist_update_item에 recheck와 reason을 넣어 다시 요청한다.
```

### MCP 도구

| 도구 | 하는 일 |
|---|---|
| checklist_create | 목록 만들기 |
| checklist_add_items | 항목 더하기 |
| checklist_get_results | 결과 읽기 (상태, 메모, 확인한 시각) |
| checklist_list | 목록과 진행 수 보기 |
| checklist_update_item | 항목 고치기, 다시 확인 요청 |
| checklist_archive | 보관하거나 다시 열기 |

에이전트는 항목을 정상으로 표시할 수 없습니다. 확인할 내용을 바꾸면 그 항목은 미확인으로 돌아갑니다.

### REST

| 요청 | 하는 일 |
|---|---|
| GET /api/lists | 목록 보기 (`project`, `include_archived=true`) |
| POST /api/lists | 목록 만들기 |
| GET /api/lists/{id} | 결과 읽기 (`status=problem`) |
| POST /api/lists/{id}/items | 항목 더하기 |
| PATCH /api/lists/{id}/items/{번호} | 항목 고치기, `{"recheck": true}` |
| POST /api/lists/{id}/archive | 보관, `{"archived": false}`면 다시 열기 |

본문은 MCP 도구의 인자와 같고 토큰이 필요합니다.

```powershell
$h = @{ Authorization = "Bearer 토큰" }
$b = '{"title":"화면 확인","items":[{"title":"저장 버튼","expect":"완료 안내가 나옴"}]}'
Invoke-RestMethod http://127.0.0.1:47800/api/lists -Method Post -Headers $h -ContentType "application/json; charset=utf-8" -Body ([Text.Encoding]::UTF8.GetBytes($b))
```

## 내려받기와 자동 업데이트

최신 exe는 [`release` 브랜치](https://github.com/SpicyGangjeong/checklist-overlay/tree/release)의 버전 폴더에 있습니다.

켠 뒤 5초, 그 뒤로는 6시간마다 이 저장소 `release` 브랜치의 `latest.json`을 읽어 지금 exe의 SHA-256과 비교합니다. 다르면 새 exe를 받아 해시를 확인하고 교체한 뒤 다시 켭니다.

- 조작 상태이거나 메모를 쓰는 중이면 고정 상태가 될 때까지 기다립니다. 보던 목록과 항목은 그대로 이어집니다.
- 직접 빌드한 exe도 해시가 다르므로 배포 버전으로 바뀝니다. 원하지 않으면 트레이 메뉴의 `업데이트`에서 `자동으로 업데이트`를 끕니다.
- 같은 메뉴에서 지금 버전과 마지막 결과를 보고 바로 확인할 수 있습니다.

## 저장과 보안

- `%LOCALAPPDATA%\ChecklistOverlay`에 `config.json`(설정, 토큰)과 `data.json`(목록)을 저장합니다. 목록은 외부로 보내지 않습니다. 인터넷은 업데이트를 확인할 때만 씁니다.
- 내 PC에서만 접속되고, 토큰이 없거나 웹페이지에서 온 요청은 거절합니다.
- 포트가 겹치면 앱을 끄고 `config.json`의 `port`를 바꿉니다. HTTP로 연결한 에이전트는 주소도 바꿔야 합니다.

## 한계

- 화면을 독점하는 전체 화면 게임은 창을 가릴 수 있습니다. 테두리 없는 창 모드를 쓰면 됩니다.
- 관리자 권한으로 실행한 프로그램이 앞에 있으면 단축키가 안 눌릴 수 있습니다.
- 클라우드에서 도는 에이전트는 내 PC에 직접 접속하지 못합니다. 이때는 붙여넣기와 결과 복사를 씁니다.

## 빌드

Windows (Visual Studio의 C++ 도구와 CMake. 1.0.2부터 배포하는 exe는 이렇게 만듭니다)

```
cmake -B build
cmake --build build --config Release
```

Linux에서 Windows용으로 (mingw-w64. 1.0.1까지 배포한 exe는 이렇게 만들었습니다)

```
cmake -B build -DCMAKE_TOOLCHAIN_FILE=mingw-w64.cmake
cmake --build build
```

- `src/core.cpp`: 저장, MCP, REST. 화면과 무관하며 `tests/test_core.cpp`로 시험합니다.
- `src/update.cpp`: 자동 업데이트
- `src/main.cpp`: 창, 단축키, 트레이, stdio 중계
- 라이브러리: cpp-httplib 0.72.0, nlohmann/json 3.12.0 (둘 다 MIT)
