1. **(1) 요구사항·총괄 결정과 다른 동작**
   - [src/MatterController.cpp:271-287](../src/MatterController.cpp#L271-L287) | **중간**: 제어·수동 새로고침의 1차 실패 뒤 재시도가 성공·포기·취소되면 1차 실패 출력이 전혀 남지 않고, 2차까지 실패해도 2차 출력만 기록돼 §4.3("1번째 실패… 켜기·끄기 실패도 같은 규칙")과 어긋남.
   - [src/MatterController.cpp:273-274](../src/MatterController.cpp#L273-L274) | **중간**: `shutdown()`에 종료 플래그/깨우기가 없어 `mRunner.cancelAll()` 이전에 종료가 진행되면 재시도가 실행될 수 있고, `cancelAll()` 뒤에도 `retryDelay_`를 끝까지 잔 뒤 차례를 잡으려 함.

2. **(2) 버그·경계값 실수 (재시도 겹침·락 순서·데이터 경쟁)**
   - [src/MatterController.cpp:285-289](../src/MatterController.cpp#L285-L289) | **높음**: `chipToolMutex_`를 푼 뒤 `recordFailure`/`recordSuccess`를 호출해, 끄기 재시도 실패 직후 새 켜기가 성공(`recordSuccess`)했는데 뒤늦은 `recordFailure(..., true)`가 기기를 확정 `OFFLINE`(5분 스킵)으로 덮어쓸 수 있음.
   - [src/MatterController.cpp:151-155](../src/MatterController.cpp#L151-L155), [src/MatterController.cpp:505-508](../src/MatterController.cpp#L505-L508) | **낮음(확인 결과)**: 옛 끄기가 `issueCommandNumber`를 발급한 뒤라면 재시도는 `chipToolMutex_` 안에서 `isLatestCommand`를 확인하므로 새 켜기 뒤에 옛 끄기 재시도가 나갈 수 없음(단, 1차 실행 중 이미 새 켜기가 왔을 때도 `sleep_for` 전에 `retryStillWanted`를 안 봐 0.5초 대기와 락 경합을 낭비함; §8 범위 밖인 발급 전 선점·1차 대기 역전은 제외).
   - [include/MatterController.hpp:215-216](../include/MatterController.hpp#L215-L216), [src/MatterController.cpp:151](../src/MatterController.cpp#L151) | **중간**: 현재 `stateMutex_ -> chipToolMutex_` 경로가 없어 즉시 교착은 없지만, `runChipTool`이 `chipToolMutex_`를 쥔 채 `stillWanted()`로 `stateMutex_`를 잡아 "가장 안쪽 락" 주석과 모순됨(추후 교착 유발 위험).
   - [src/MatterController.cpp:230-235](../src/MatterController.cpp#L230-L235) | **낮음**: 출력이 4KiB를 넘고 마지막 4KiB가 끝에만 `\n`이 있는 긴 한 줄이면 `tail.erase(0, firstLineEnd + 1)`가 전체를 지워 빈 문자열을 반환함.
   - [src/MatterController.cpp:717-726](../src/MatterController.cpp#L717-L726) | **낮음**: `output`이 비어 출력을 남기지 않아도 `lastOutputLogAt`을 갱신해 이후 1시간 출력을 막으며, 공백·색상코드만 있는 출력이면 내용 없이 `"chip-tool 출력 끝부분:"` 헤더만 찍힘.

3. **(3) 보안·데이터 손실 위험**
   - 이상 없음 (제어·조회 인자에 비밀값이 없고, ANSI·제어문자 제거 및 줄별 `[MatterController]` 접두사로 로그 위조를 차단함).

4. **(4) 기존 코드 패턴과 어긋난 곳**
   - [src/MatterController.cpp:725](../src/MatterController.cpp#L725) | **낮음**: 파일 내 다른 로그와 달리 `<<` 대신 `"...\n" + failureOutputForLog(output)` 문자열 결합을 사용해 불필요한 임시 문자열을 생성함.
   - [include/MatterController.hpp:213](../include/MatterController.hpp#L213) | **낮음**: `stateMutex_` 보호 대상 주석에 새로 추가된 `mLastCommandNumber`가 누락됨.

5. **(5) 더 단순하게 쓸 수 있는 곳**
   - [src/MatterController.cpp:591-592](../src/MatterController.cpp#L591-L592) | **낮음**: `shouldSkipAutomaticRead`와 `isConfirmedOffline`가 `stateMutex_`와 `mFailureStreaks`를 연속 두 번 조회하므로, 스킵 시 반환할 상태를 한 번에 돌려주는 단일 헬퍼로 합치면 락·조회와 중간 상태 어긋남을 줄일 수 있음.

## 총괄 판정 (2026-12-23, [Server] 팀)
- **반영**: 1-①(첫 실패 출력도 남김), 2-①(더 새 명령이 있으면 옛 명령의 실패를 기록하지 않음, 대기 전에도 확인), 2-③(락 주석), 2-④(긴 한 줄), 2-⑤(빈 출력), 4-②(주석).
- **반영 안 함**: 1-② 종료 순서는 `beginShutdown` → `cancelAll`이 먼저라 재시도가 실행되지 않고, 0.5초 지연은 승인된 설계다. 4-① 한 문자열로 합쳐 써야 다른 스레드의 로그가 끼지 않는다. 5-① 조회 두 번의 비용이 작고, 합치면 함수의 뜻이 흐려진다.
