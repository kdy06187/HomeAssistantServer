# 사전 브리핑 — Matter 끊김 판정·재시도·실패 로그 (REQ-28~30, D1~D5 모두 A안)

## 고칠 앱 코드 파일 (파일 · 이유)
- [include/MatterController.hpp](../include/MatterController.hpp) · 1차 실패 쿨다운(30초)·제어 재시도 대기(0.5초, 생성자 기본 인자 주입)·로그 주기(1시간) 상수 추가, `mOfflineNodes`를 기기별 연속 실패 횟수·마지막 실패 시각·마지막 출력 로그 시각·최신 제어 명령 번호를 담는 상태로 확장, 출력 정제 및 재시도/판정 내부 헬퍼 선언.
- [src/MatterController.cpp](../src/MatterController.cpp) · **REQ-28(D1·D2-A)**: 자동 조회 1회 실패 시 `"UNKNOWN"` + 30초 쉼, 연속 2회 실패 시 `"OFFLINE"` + 5분 간격, 성공 시 0 초기화 및 수동 새로고침 1회 재시도. **REQ-29(D3·D4-A)**: 비-`OFFLINE` 기기의 `turnOn`/`turnOff` 실패 시 차례 해제 후 0.5초 대기·1회 재시도 및 차례 재획득 직후 명령 번호 비교로 옛 명령 포기. **REQ-30(D5-A)**: 1차·`OFFLINE` 전환·이후 1시간마다 끝 4KiB 출력(ANSI 색상·제어문자 제거, 줄별 `[MatterController]` 접두사) 및 1회 실패/회복 집계 로그 기록. `removeDeviceRegistration`에서 새 기기 상태 정리.

## 읽어야 할 관련 코드 (파일:줄 · 무엇)
- [docs/23_변경목록-Matter-끊김판정.md:27-186](../docs/23_변경목록-Matter-끊김판정.md#L27-L186) · REQ-28~30 완료 기준, D1~D5(모두 A안), 안전장치·로그 규칙.
- [src/MatterController.cpp:118-247](../src/MatterController.cpp#L118-L247) · `runChipTool`(차례 대기·실행·오류 로그), `logTail`(4KiB 절단), `runChipToolCommand`(성공/실패/오프라인 판정), `removeDeviceRegistration`(상태 정리).
- [src/MatterController.cpp:380-567](../src/MatterController.cpp#L380-L567) · `turnOn`/`turnOff`, `readDeviceState`, `readEnergy`·전력 조회 2종, `shouldSkipAutomaticRead`/`markOffline`/`clearOffline`.
- [src/DeviceManager.cpp:208-235](../src/DeviceManager.cpp#L208-L235) · `executeHardware`: `SendOutcome::Busy`만 상태 유지+502, `Unreachable`은 `OFFLINE` 저장+502.
- [src/DeviceManager.cpp:352-404](../src/DeviceManager.cpp#L352-L404) · `refreshState`(`"UNKNOWN"`이면 상태·`offlineSince` 불변)와 `runHealthCheck`(`ON`/`OFF`일 때만 `readEnergy` 호출 → D1-A가 `DeviceManager` 수정 없이 동작하는 근거).
- [src/HTTPServer.cpp:420-439](../src/HTTPServer.cpp#L420-L439), [src/HTTPServer.cpp:497-506](../src/HTTPServer.cpp#L497-L506) · 제어(E2)와 `?isManualRefresh=true`(E5) 전달 경로(소켓 5초 타임아웃은 핸들러 실행 시간에 무관, [L83-89](../src/HTTPServer.cpp#L83-L89)).
- [src/ScheduleService.cpp:91-116](../src/ScheduleService.cpp#L91-L116), [src/DelayedCommandScheduler.cpp:62-97](../src/DelayedCommandScheduler.cpp#L62-L97) · 예약·지연 끄기 모두 `DeviceManager::executeCommand` 경유(락 밖 실행).

## 따라야 할 기존 패턴 (근거 파일:줄)
- **락 순서 및 락 밖 실행**: `stateMutex_`와 `fileMutex_`는 동시에 잡지 않으며, 두 락을 쥔 채 `chipToolMutex_`를 잡거나 `mRunner.run`을 호출하지 않는다([include/MatterController.hpp:179-184](../include/MatterController.hpp#L179-L184), [tests/integration/MatterControllerTest.cpp:699-709](../tests/integration/MatterControllerTest.cpp#L699-L709)). 명령 번호 검증은 `chipToolMutex_` 획득 뒤 `stateMutex_`를 짧게 잡고 풀어 `mRunner.run` 전에 마친다.
- **시간 측정·테스트 주입**: 30초·5분·1시간 판정은 반드시 주입된 `clock_.steadyNow()`를 사용한다([src/MatterController.cpp:553-563](../src/MatterController.cpp#L553-L563)). 0.5초 재시도 대기는 `chipToolWaitLimit`처럼 생성자 기본 인자로 주입 가능하게 둔다([include/MatterController.hpp:24-28](../include/MatterController.hpp#L24-L28), [tests/integration/MatterControllerTest.cpp:837-856](../tests/integration/MatterControllerTest.cpp#L837-L856)).
- **실패·취소·차례 없음 구분**: `result.cancelled`와 `result.busy`는 기기 탓이 아니므로 실패 횟수에 세지 않고 `OFFLINE`도 표시하지 않는다([src/MatterController.cpp:211-214](../src/MatterController.cpp#L211-L214), [include/ChipToolRunner.hpp:6-13](../include/ChipToolRunner.hpp#L6-L13)).

## 놓치기 쉬운 경계 조건 (요구사항 문장 근거와 함께)
- **1회 실패 30초 쉼 중 반환값**: *"1번 실패: 저장된 상태 유지, 30초 안에는 chip-tool 실행 0회"* (REQ-28). 30초 쿨다운 중 자동 `readDeviceState`가 기존처럼 `"OFFLINE"`을 반환하면 `DeviceManager::refreshState`가 즉시 `OFFLINE`으로 저장해 버리므로 반드시 `"UNKNOWN"`을 반환해야 한다(2회 이상 확정 `OFFLINE`의 5분 쿨다운만 `"OFFLINE"` 반환).
- **상태·전력 실패 합산 및 15초 폴링**: *"실패는 상태 조회와 전력 조회를 합쳐서 센다. 어느 쪽이든 성공하면 0으로 돌아간다"* (§4.1). `readEnergy` 내부 `readActivePowerText` 성공→`readCumulativeEnergyText` 실패 시 1회 실패가 되고, 반대로 상태 1회 실패 뒤 30초 경과 후 전력 조회(E6)가 실패하면 연속 2회로 `OFFLINE`이 된다.
- **재시도 사이 차례 해제와 새 명령 확인 시점**: *"그 사이 차례를 놓아 기다리던 다른 명령이 먼저 실행될 수 있게 한다"* / *"chip-tool 차례를 얻은 뒤에 더 새로운 명령이 있으면 다시 보내지 않는다"* (§4.2). 0.5초 대기는 `chipToolMutex_` 밖에서 수행하고, 재시도 차례를 잡은 **직후** `mRunner.run` 전에 최신 명령 번호를 재확인한다.
- **서버 종료 중 재시도 금지**: *"종료 중에는 다시 보내지 않음"* (§4.2). 현재 `MatterController::shutdown()`([src/MatterController.cpp:75-77](../src/MatterController.cpp#L75-L77))은 로그만 출력하므로, `shutdown()` 시점에 종료 플래그(또는 `condition_variable` 깨우기)로 0.5초 대기를 깨고 재시도를 막아야 한다.
- **ANSI 색상 코드·제어문자 정제 순서**: *"끝 4KiB만, 제어문자 없음"* / *"색상 코드를 지우고 줄마다 `[MatterController]`를 붙인다"* (REQ-30, §4.3). ESC(`\x1b`)만 먼저 지우면 `[0;32m` 조각이 남으므로 ANSI 이스케이프 시퀀스를 먼저 제거한 뒤 나머지 제어문자를 걸러야 한다. 기존 페어링 실패 로그 테스트([tests/integration/MatterControllerTest.cpp:324-335](../tests/integration/MatterControllerTest.cpp#L324-L335))가 쓰는 `logTail()` 계약은 깨지 않도록 분리·주의한다.
- **이미 `OFFLINE`인 기기는 1회만 시도**: *"이미 `OFFLINE`인 기기는 지금처럼 1번만 묻는다"* (D2-A), *"이미 `OFFLINE`인 기기에도 재시도 안 함"* (D3-A). 수동 새로고침과 켜기·끄기 모두 호출 시점에 이미 확정 `OFFLINE`인지 확인해 재시도를 건너뛴다.

## 영향받을 수 있는 다른 파일 (없으면 '없음')
- 앱 코드 기준 원칙상 **없음**([docs/23_변경목록-Matter-끊김판정.md:45](../docs/23_변경목록-Matter-끊김판정.md#L45)에 `ProcessChipToolRunner`, `DeviceManager`, `ScheduleService`, `HTTPServer` 미변경 명시).
- 단, 아래 1건의 결정에 따라 간접 영향 가능:
  - `include/ProtocolDriver.hpp` · [src/DeviceManager.cpp:222-235](../src/DeviceManager.cpp#L222-L235): 새 명령에 밀려 포기한 옛 명령을 `SendOutcome::Busy`로 반환하면 수정 불필요(502+상태 유지). 별도 `SendOutcome` 값을 두려면 두 파일 수정 필요.
  - (참고·별도 담당자) [tests/integration/MatterControllerTest.cpp:118-165](../tests/integration/MatterControllerTest.cpp#L118-L165), [L737-747](../tests/integration/MatterControllerTest.cpp#L737-L747)의 기존 테스트 4개 기대값이 바뀜.

## 요구사항에서 애매한 점 (구현 전에 확인할 것)
1. **포기한 옛 명령의 `SendOutcome` 반환 방식**: `DeviceManager`를 건드리지 않고 `SendOutcome::Busy`를 재사용할지(502+상태 유지되나 `DeviceManager`가 `"드라이버 사용 중"` 로그 출력), 아니면 별도 `SendOutcome`을 추가할지.
2. **수동 새로고침(D2-A)의 2회 시도 규칙**: (a) 이미 1회 자동 실패 상태인 기기에 수동 새로고침이 와서 1번 실패하면 바로 `OFFLINE`인지, 요청 안에서 1번 더 묻는지, (b) 요청 내 재시도 전 0.5초 대기 및 차례 해제를 하는지 즉시 재실행하는지.
3. **제어(REQ-29) 1차 실패 뒤 재시도가 포기·`Busy`·`Cancelled`가 된 경우**: 1차 실패를 기기의 연속 실패 카운트(1회)로 반영할지, 카운트를 변경하지 않을지.
4. **REQ-30 1시간 로그 억제 타이머 초기화 조건**: 온라인 회복 후 다시 1회 실패가 나면 1시간 이내라도 출력 끝부분을 바로 남기는지, 그리고 4KiB 상한이 원본 기준인지 `[MatterController]` 접두사 포함 기준인지.
5. **집계용 로그 문구·범위**: §4.3·§7의 `1번 실패, 다시 확인 예정`, `1번 실패 뒤 회복` 정확한 문구 포맷과 제어 재시도 성공도 `1번 실패 뒤 회복`에 포함할지.

## 총괄 결정 (2026-12-23, [Server] 팀)
1. 포기한 옛 명령은 `SendOutcome::Busy`로 답한다. `DeviceManager`를 고치지 않고 502 + 상태 유지가 된다. 이유는 `MatterController`가 따로 로그로 남긴다.
2. 새로고침은 확정 `OFFLINE`이 아니면 늘 최대 2번 묻는다(자동 실패 1번이 있어도 같음). 재시도 전 0.5초 쉬고 차례를 놓는 것은 제어와 같다.
3. 재시도가 포기·차례 없음·취소로 끝나면 실패로 세지 않는다. 더 새 명령이 성공한 뒤에 옛 실패가 덧붙는 것을 막는다.
4. 회복하면 로그 제한도 처음으로 돌아간다. 4KiB는 접두사를 붙이기 전 크기다.
5. 문구는 `1번 실패, 다시 확인 예정` / `1번 실패 뒤 회복`. 제어·새로고침의 재시도 성공은 `재시도 성공`으로 따로 남겨 자동 확인의 효과와 섞지 않는다.
6. 동시에 줄 서 있던 자동 조회 둘이 연달아 실패해도 30초 안이면 한 번으로 센다.
