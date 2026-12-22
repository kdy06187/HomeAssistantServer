#pragma once
#include "Clock.hpp"
#include "CopyOutcome.hpp"
#include <filesystem>
#include "ProtocolDriver.hpp"
#include "ChipToolRunner.hpp"
#include <optional>
#include <string>
#include <cstdint>
#include <vector>
#include <thread>
#include <mutex>
#include <atomic>
#include <chrono>
#include <unordered_set>
#include <unordered_map>
#include "MatterSetupCode.hpp"

class MatterController : public ProtocolDriver {
public:
    // chip-tool은 모두 runner로 실행한다(셸 없음). runner는 이 객체보다 오래 살아야 한다.
    // parseSetupPin: 설정 코드 → PIN(실제는 ::parseSetupPin, 테스트는 가짜). 코드 검증·PIN 마스킹용. 경로는 build/ 기준 기본값
    // storageDirectory: chip-tool 저장소(fabric 키·KVS). 기본값 /tmp는 tmpfs라 재부팅하면 페어링이 사라지므로
    // 영구 폴더를 모든 chip-tool 실행에 --storage-directory로 넘긴다. Initialize가 0700으로 만든다
    // chipToolWaitLimit: 짧은 명령이 차례를 기다리는 상한(시험에서만 짧게 준다)
    // clock: 오프라인 기기를 다시 확인할 때를 잰다. 이 객체보다 오래 살아야 한다
    MatterController(ChipToolRunner& runner, SetupPinParser parseSetupPin, const Clock& clock,
                     std::string chipToolPath = "../third_party/connectedhomeip/out/host/chip-tool",
                     std::string configFilePath = "../config/registered_devices.txt",
                     std::string storageDirectory = "../config/chip-tool",
                     std::chrono::milliseconds chipToolWaitLimit = kChipToolWaitLimit);
    ~MatterController();

    // 백업용: chip-tool 저장소와 등록 파일을 destination(이미 있는 폴더)에 복사한다(폴더 0700, 파일 0600).
    // chip-tool이 돌고 있으면 기다리지 않고 Busy. fabric 키가 들어 있으므로 destination은 소유자 전용이어야 한다
    CopyOutcome copyRegistrationTo(const std::filesystem::path& destination);

    static constexpr ProtocolCapabilities kCapabilities{false, true, false, {}, {}};
    ProtocolCapabilities capabilities() const override { return kCapabilities; }
    bool isValidCommissionPayload(const std::string& payload) const override;

    // chip-tool 제한 시간(9번 실기에서 확인)
    static constexpr std::chrono::milliseconds kCommandTimeout{5000};     // 제어·상태·전력
    static constexpr std::chrono::milliseconds kSlowCommandTimeout{10000}; // 시리얼 읽기·unpair
    static constexpr std::chrono::milliseconds kPairingTimeout{180000};   // BLE+Wi-Fi 페어링
    // 오프라인 기기의 자동 재확인 간격. 꺼진 기기 하나가 chip-tool을 5분에 최대 kCommandTimeout만큼만 차지한다
    static constexpr std::chrono::minutes kOfflineRetryInterval{5};
    // chip-tool은 한 번에 하나만 돈다. 짧은 명령(제어·상태·전력)은 차례를 이만큼만 기다리고 건너뛴다
    static constexpr std::chrono::milliseconds kChipToolWaitLimit{10000};
    // 이보다 짧은 비밀값은 가리지 않는다(SSID) 또는 실패 출력을 남기지 않는다(비밀번호·코드·PIN)
    static constexpr std::size_t kMinMaskableSecretBytes = 4;
    // 페어링 실패 로그에 남기는 출력 끝부분 크기
    static constexpr std::size_t kFailureLogTailBytes = 4096;

    // 페어링 출력에서 가릴 값: SSID(4바이트 이상)·비밀번호·설정 코드·PIN, 빈 값 제외
    static std::vector<std::string> pairingSecrets(const std::string& wifiSsid, const std::string& wifiPassword,
                                                   const std::string& manualPincode, const std::string& pinText);
    static bool hasShortSecret(const std::string& wifiPassword, const std::string& manualPincode, const std::string& pinText);
    static std::string logTail(const std::string& output);

    // =========================================================
    // 1. 생명주기 (Lifecycle) 관리
    // =========================================================
    /**
     * @brief Matter 스택 및 이벤트 루프를 초기화합니다.
     * @return 성공 여부 (true/false)
     */
    bool Initialize();

    /**
     * @brief Matter 스택을 안전하게 종료하고 메모리를 해제합니다.
     */
    void shutdown();

    // =========================================================
    // 3. 기기 제어 (제어 - Controller 역할)
    // =========================================================
    SendOutcome turnOn(uint64_t nodeId,uint16_t endpointId);
    SendOutcome turnOff(uint64_t nodeId,uint16_t endpointId);

    // 인터페이스 구현
    bool sendCommand(const std::string& deviceId, const DeviceCommand& command) override;
    SendOutcome trySendCommand(const std::string& deviceId, const DeviceCommand& command) override;
    Result<CommissionOutcome> commission(const CommissionRequest& request,
                                         const std::unordered_set<std::string>& activeDeviceIds,
                                         const std::atomic<bool>& cancelRequested) override;
    // accepted면 매핑·등록 파일 기록, 아니면 이번에 페어링한 노드만 unpair(기존 매핑 그대로)
    void finalizeCommission(const CommissionOutcome& outcome, bool accepted) override;
    bool unpairDevice(const std::string& deviceId) override;
    std::string readDeviceState(const std::string& deviceId, bool isManualRequest) override;
    Result<EnergyReading> readEnergy(const std::string& deviceId) override;

    bool removeDeviceRegistration(const std::string& serialNumber);
    // 그 노드가 페어링 중인지(상태 확인·테스트용, 메모리만 읽는다)
    bool isPairing(uint64_t nodeId);

    

    std::string getPowerUsage(std::string deviceId, bool isManualRequest = false);
    std::string getCumulativeEnergy(std::string deviceId, bool isManualRequest = false);

private:
    // 노드 번호를 받는 전력 조회. readEnergy가 매핑을 한 번만 읽어 두 조회에 같은 번호를 쓰게 한다
    std::string readActivePowerText(uint64_t nodeId, bool isManualRequest);
    std::string readCumulativeEnergyText(uint64_t nodeId, bool isManualRequest);
    std::string mChipToolPath;
    Result<CommissionOutcome> commissionDevice(uint64_t nodeId, const std::string& name, const std::string& manualPincode,
                          const std::string& wifiSsid, const std::string& wifiPassword,
                          const std::atomic<bool>& cancelRequested);
    // chip-tool 한 번 실행 결과. ok는 "정상 실행·정상 종료(0)"일 때만 true —
    // 시간 초과·실행 실패·비정상 종료는 출력에 성공 표지가 있어도 실패다
    struct ChipToolOutcome {
        bool ok = false;
        bool cancelled = false;  // 서버 종료 등으로 취소됨: 실패지만 기기 탓이 아니다(오프라인 표시 안 함)
        bool timedOut = false;   // 제한 시간이 지나 강제로 끝냄(페어링이면 E8 COMMISSION_TIMEOUT)
        bool busy = false;       // 다른 chip-tool이 돌고 있어 실행하지 않음: 기기 탓이 아니다(오프라인 표시 안 함)
        std::string output;
    };
    // chip-tool 차례를 어떻게 기다리나. Bounded: 상한까지만 기다리고 busy로 건너뜀(제어·조회·전력).
    // UntilFree: 끝까지 기다림(페어링·시리얼·unpair — 건너뛰면 등록·해제가 어긋난다)
    enum class ChipToolWait { Bounded, UntilFree };
    // logDuration: 페어링·시리얼·unpair처럼 느린 명령만 걸린 시간을 남긴다(60초 헬스체크 조회는 남기지 않음)
    ChipToolOutcome runChipTool(const std::vector<std::string>& subcommand, std::chrono::milliseconds timeout,
                                ChipToolWait wait, const std::vector<std::string>& secretsToMask = {},
                                bool logDuration = false);
    static void logChipToolDuration(const std::vector<std::string>& subcommand, const ProcessResult& result,
                                    std::chrono::steady_clock::duration elapsed);
    // 제어·조회용: 실패·성공 표지 없음·오류 키워드면 "OFFLINE"(오프라인 명부 갱신), 취소면 "UNKNOWN",
    // 차례를 못 얻었으면 kBusyMarker(내부 표지, 밖으로 내보내지 않음), 아니면 출력
    static constexpr const char* kBusyMarker = "BUSY";
    std::string runChipToolCommand(const std::vector<std::string>& subcommand, const std::string& deviceId);
    ChipToolRunner& mRunner;
    SetupPinParser mParseSetupPin;

    // 새 커미셔닝에 쓸 노드 ID를 정하고 같은 락 안에서 "페어링 중"으로 표시한다.
    // 시각 기반이되 이전 발급보다 크게, 이미 쓰는 번호는 건너뛴다(같은 초 두 번 커미셔닝해도 겹치지 않음)
    uint64_t reserveNodeIdForPairing();
    // 범위를 벗어나면(예외 포함) "페어링 중" 표시를 반드시 푼다
    class PairingGuard {
    public:
        PairingGuard(MatterController& owner, uint64_t nodeId) : owner_(owner), nodeId_(nodeId) {}
        ~PairingGuard() { owner_.setPairing(nodeId_, false); }
        PairingGuard(const PairingGuard&) = delete;
        PairingGuard& operator=(const PairingGuard&) = delete;
    private:
        MatterController& owner_;
        uint64_t nodeId_;
    };
    uint64_t mLastIssuedNodeId = 0; // stateMutex_
    // 시리얼을 읽는다(매핑·등록 파일은 쓰지 않음). 시리얼 읽기가 취소됐으면 nullopt
    std::optional<std::string> onDevicePairingComplete(uint64_t nodeId, const std::string& deviceName,
                                                       const std::atomic<bool>& cancelRequested);
    bool saveDeviceRegistration(const std::string& serialNumber,uint64_t nodeId);
    // 등록 파일 읽기·쓰기(호출자가 fileMutex_를 잡는다). 쓰기는 임시 파일 → fsync → rename으로 원자적
    std::vector<std::string> readRegistrationLinesLocked();
    bool writeRegistrationLinesLocked(const std::vector<std::string>& lines);
    std::string mConfigFilePath;
    std::string mStorageDirectory;

    // 페어링 중인 기기의 NodeId를 저장
    std::unordered_set<uint64_t> mPairingNodes;

    std::unordered_map<std::string, uint64_t> mSerialToNodeId;
    // 취소(종료)면 nullopt. 시리얼을 지원하지 않는 기기면 UNKNOWN_SERIAL_<노드>
    std::optional<std::string> getDeviceSerialNumber(uint64_t nodeId, const std::atomic<bool>& cancelRequested);
    std::uint64_t getNodeId(const std::string& serialNumber);
    // 오프라인 상태인 기기의 NodeId(문자열)와 타임아웃 발생 시간을 기록
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> mOfflineNodes;

    void setPairing(uint64_t nodeId, bool pairing);
    // 자동 조회를 건너뛸지: 마지막 실패 뒤 kOfflineRetryInterval이 안 지났으면 true.
    // 지나면 한 번 다시 시도하고, 또 실패하면 실패 시각이 새로 적혀 다시 기다린다
    bool shouldSkipAutomaticRead(const std::string& nodeIdText);
    bool markOffline(const std::string& nodeIdText);  // 새로 오프라인이 됐으면 true
    bool clearOffline(const std::string& nodeIdText); // 명부에 있었으면 true

    // 두 락은 동시에 잡지 않는다. chip-tool 실행은 항상 락 밖에서 한다
    std::mutex stateMutex_; // mSerialToNodeId, mOfflineNodes, mPairingNodes
    std::mutex fileMutex_;  // mConfigFilePath 읽기·쓰기
    // chip-tool 실행 차례(runChipTool 안에서만). chip-tool 저장소는 잠금 없이 고정 이름 임시 파일에 써서
    // 바꿔 끼우므로 두 실행이 겹치면 서로 덮어쓴다. 가장 안쪽 락: 위 두 락을 쥔 채 잡지 않는다
    std::timed_mutex chipToolMutex_;
    // UntilFree 명령(페어링·시리얼, 최대 180초)이 돌고 있으면 true. Bounded 명령은 이때 기다리지 않고 바로 busy
    std::atomic<bool> exclusiveRunning_{false};
    const std::chrono::milliseconds chipToolWaitLimit_;
    const Clock& clock_;
};