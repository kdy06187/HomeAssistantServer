#include <gtest/gtest.h>
#include <sqlite3.h>
#include "DatabaseManager.hpp"
#include "DeviceManager.hpp"
#include "support/CommissionTestHelper.hpp"
#include "DriverManager.hpp"
#include "MatterController.hpp"
#include "fakes/FakeChipToolRunner.hpp"
#include "fakes/FakeClock.hpp"
#include "fakes/FakeProtocolDriver.hpp"
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <set>
#include <sstream>
#include <thread>

using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

const std::string kChipTool = "/fake/chip-tool";
const std::atomic<bool> kNotCancelled{false};
const std::string kGoodCode = "34970112332";
const std::string kGoodQrCode = "MT:Y.K9042C00KA0648G00";  // SDK 예제 QR(같은 PIN)
constexpr uint32_t kGoodPin = 20202021;

Result<uint32_t> fakePinParser(const std::string& code) {
    if (code == kGoodCode || code == kGoodQrCode) return Result<uint32_t>::success(kGoodPin);
    return Result<uint32_t>::failure(ErrorCode::CommissionFailed, "bad code");
}

bool startsWith(const std::vector<std::string>& sub, std::initializer_list<const char*> prefix) {
    std::size_t i = 0;
    for (const char* part : prefix) {
        if (i >= sub.size() || sub[i] != part) return false;
        ++i;
    }
    return true;
}

// 제한 시간 안에 끝나지 않으면 프로세스를 끝낸다(교착이면 영원히 멈추는 대신 실패)
class DeadlockWatchdog {
public:
    explicit DeadlockWatchdog(std::chrono::seconds limit)
        : thread_([this, limit] {
              std::unique_lock<std::mutex> lock(mutex_);
              if (!cv_.wait_for(lock, limit, [this] { return done_; })) {
                  std::cerr << "[MatterControllerTest] 제한 시간 초과: 교착 의심" << std::endl;
                  std::abort();
              }
          }) {}
    ~DeadlockWatchdog() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            done_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool done_ = false;
    std::thread thread_;
};

// 가짜 러너 + 임시 등록 파일로 MatterController를 조립한다(실제 chip-tool·Matter SDK 없음)
class MatterControllerTest : public ::testing::Test {
protected:
    void SetUp() override {
        dir_ = fs::temp_directory_path() /
               (std::string("hac_matter_test_") + std::to_string(::getpid()) + "_" +
                ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(dir_);
        fs::create_directories(dir_);
        configPath_ = (dir_ / "registered_devices.txt").string();
        std::ofstream(configPath_) << "SN-1,101\nSN-2,102\n";
        storagePath_ = (dir_ / "chip-tool").string();
        controller = std::make_unique<MatterController>(runner, fakePinParser, clock, kChipTool, configPath_, storagePath_,
                                                        MatterController::kChipToolWaitLimit, 1ms);
        ASSERT_TRUE(controller->Initialize());
    }
    void TearDown() override {
        controller.reset();
        fs::remove_all(dir_);
    }

    std::string readConfig() {
        std::ifstream in(configPath_);
        std::stringstream ss;
        ss << in.rdbuf();
        return ss.str();
    }
    std::vector<std::vector<std::string>> subcommands() {
        std::vector<std::vector<std::string>> result;
        for (const auto& call : runner.callsSnapshot()) result.emplace_back(call.args.begin() + 1, call.args.end());
        return result;
    }

    fs::path dir_;
    std::string configPath_;
    std::string storagePath_;
    std::vector<std::string> storageArgs() const { return {"--storage-directory", storagePath_}; }
    FakeChipToolRunner runner;
    FakeClock clock;
    std::unique_ptr<MatterController> controller;
};

// ---- 인자·제한 시간 ----

TEST_F(MatterControllerTest, ControlPassesArgumentArrayWithConfiguredPathAndTimeout) {
    EXPECT_TRUE(controller->sendCommand("SN-1", DeviceCommand::turnOn()));
    const auto calls = runner.callsSnapshot();
    ASSERT_EQ(calls.size(), 1u);
    EXPECT_EQ(calls[0].args, (std::vector<std::string>{kChipTool, "onoff", "on", "101", "1", "--storage-directory", storagePath_}));
    EXPECT_EQ(calls[0].timeout, MatterController::kCommandTimeout);
    EXPECT_TRUE(calls[0].stdinText.empty());
}

TEST_F(MatterControllerTest, ControlFailureMarksOfflineAndAutomaticReadIsSkipped) {
    runner.respond = [](const std::vector<std::string>&) { return FakeChipToolOutput::timeout(); };
    EXPECT_FALSE(controller->sendCommand("SN-1", DeviceCommand::turnOff()));

    EXPECT_EQ(controller->readDeviceState("SN-1", false), "OFFLINE");  // 오프라인 명부 → chip-tool 생략
    EXPECT_EQ(runner.callsSnapshot().size(), 2u);

    runner.respond = [](const std::vector<std::string>&) { return FakeChipToolOutput::ok("Data = true"); };
    EXPECT_EQ(controller->readDeviceState("SN-1", true), "ON");  // 수동 새로고침은 실행, 온라인 복구
    EXPECT_EQ(controller->readDeviceState("SN-1", false), "ON");
}

// 한 번 끊긴 기기를 조작 없이 다시 찾는다. 재시도가 실패하면 간격을 새로 잰다
TEST_F(MatterControllerTest, OfflineDeviceIsRetriedAutomaticallyAfterInterval) {
    const auto interval = MatterController::kOfflineRetryInterval;
    runner.respond = [](const std::vector<std::string>&) { return FakeChipToolOutput::timeout(); };
    EXPECT_EQ(controller->readDeviceState("SN-1", false), "UNKNOWN");
    ASSERT_EQ(runner.callsSnapshot().size(), 1u);

    clock.advance(MatterController::kFirstFailureRetryInterval);
    EXPECT_EQ(controller->readDeviceState("SN-1", false), "OFFLINE");
    ASSERT_EQ(runner.callsSnapshot().size(), 2u);

    clock.advance(interval - 1s);
    EXPECT_EQ(controller->readDeviceState("SN-1", false), "OFFLINE");
    EXPECT_EQ(runner.callsSnapshot().size(), 2u);

    clock.advance(1s);  // 간격이 찼다: 다시 시도하지만 또 실패
    EXPECT_EQ(controller->readDeviceState("SN-1", false), "OFFLINE");
    EXPECT_EQ(runner.callsSnapshot().size(), 3u);
    EXPECT_EQ(controller->readDeviceState("SN-1", false), "OFFLINE");
    EXPECT_EQ(runner.callsSnapshot().size(), 3u);

    runner.respond = [](const std::vector<std::string>&) { return FakeChipToolOutput::ok("Data = true"); };
    clock.advance(interval);
    EXPECT_EQ(controller->readDeviceState("SN-1", false), "ON");
    EXPECT_EQ(controller->readDeviceState("SN-1", false), "ON");  // 복구 뒤에는 매번 읽는다
    EXPECT_EQ(runner.callsSnapshot().size(), 5u);
}

// 한 기기의 실패가 다른 기기의 자동 조회를 막지 않는다
TEST_F(MatterControllerTest, OfflineRetryIsTrackedPerDevice) {
    runner.respond = [](const std::vector<std::string>& sub) {
        return sub.size() > 3 && sub[3] == "101" ? FakeChipToolOutput::timeout() : FakeChipToolOutput::ok("Data = false");
    };
    EXPECT_EQ(controller->readDeviceState("SN-1", false), "UNKNOWN");
    EXPECT_EQ(controller->readDeviceState("SN-2", false), "OFF");
    EXPECT_EQ(controller->readDeviceState("SN-1", false), "UNKNOWN");
    EXPECT_EQ(runner.callsSnapshot().size(), 2u);
}

TEST_F(MatterControllerTest, ReadStateParsesOnOff) {
    runner.respond = [](const std::vector<std::string>& sub) {
        EXPECT_TRUE(startsWith(sub, {"onoff", "read", "on-off", "102", "1"}));
        return FakeChipToolOutput::ok("Data = false");
    };
    EXPECT_EQ(controller->readDeviceState("SN-2", true), "OFF");
}

TEST_F(MatterControllerTest, ReadEnergyRunsBothReadsAndParses) {
    runner.respond = [](const std::vector<std::string>& sub) {
        if (startsWith(sub, {"electricalpowermeasurement"})) return FakeChipToolOutput::ok("ActivePower: 15230");
        return FakeChipToolOutput::ok("Energy: 1048576");
    };
    const auto reading = controller->readEnergy("SN-1");
    ASSERT_TRUE(reading.ok());
    EXPECT_EQ(reading.value->activePower_mW, 15230);
    EXPECT_EQ(reading.value->cumulative_mWh, 1048576);
    EXPECT_EQ(runner.callsSnapshot().size(), 2u);
}

TEST_F(MatterControllerTest, ReadEnergySkipsSecondCallWhenFirstIsOffline) {
    runner.respond = [](const std::vector<std::string>&) { return FakeChipToolOutput::timeout(); };
    const auto reading = controller->readEnergy("SN-1");
    EXPECT_EQ(reading.error.code, ErrorCode::DeviceUnreachable);
    EXPECT_EQ(runner.callsSnapshot().size(), 1u);
}

TEST_F(MatterControllerTest, ReadEnergyForUnknownSerialRunsNothing) {
    EXPECT_EQ(controller->readEnergy("NOPE").error.code, ErrorCode::DeviceNotFound);
    EXPECT_TRUE(runner.callsSnapshot().empty());
}

// ---- chip-tool 저장소 ----

// 모든 chip-tool 실행(제어·상태·전력 2종·페어링·시리얼·해제)이 같은 저장소 옵션으로 끝난다
TEST_F(MatterControllerTest, EveryChipToolCallUsesStorageDirectory) {
    runner.respond = [](const std::vector<std::string>& sub) {
        if (startsWith(sub, {"pairing", "code-wifi"})) return FakeChipToolOutput::ok("Device commissioning completed with success");
        if (startsWith(sub, {"basicinformation"})) return FakeChipToolOutput::ok("SerialNumber: SN-NEW");
        if (startsWith(sub, {"onoff", "read"})) return FakeChipToolOutput::ok("Data = true");
        if (startsWith(sub, {"electricalpowermeasurement"})) return FakeChipToolOutput::ok("ActivePower: 1500");
        if (startsWith(sub, {"electricalenergymeasurement"})) return FakeChipToolOutput::ok("Energy: 2000");
        return FakeChipToolOutput::ok("");
    };
    EXPECT_TRUE(controller->sendCommand("SN-1", DeviceCommand::turnOn()));
    EXPECT_TRUE(controller->sendCommand("SN-1", DeviceCommand::turnOff()));
    controller->readDeviceState("SN-1", true);
    controller->readEnergy("SN-1");
    ASSERT_TRUE(controller->commission(CommissionRequest{"plug", kGoodCode, "wifi", "pw"}, {}, kNotCancelled).ok());
    EXPECT_TRUE(controller->unpairDevice("SN-2"));

    std::set<std::string> kinds;
    for (const auto& call : runner.callsSnapshot()) {
        ASSERT_GE(call.args.size(), 4u);
        EXPECT_EQ(std::vector<std::string>(call.args.end() - 2, call.args.end()), storageArgs()) << call.args[1];
        kinds.insert(call.args[1] + " " + call.args[2]);
    }
    EXPECT_EQ(kinds, (std::set<std::string>{"onoff on", "onoff off", "onoff read", "electricalpowermeasurement read",
                                            "electricalenergymeasurement read", "pairing code-wifi",
                                            "basicinformation read", "pairing unpair"}));
}

// 저장소 폴더는 Initialize가 0700으로 만들고, 이미 있으면 권한을 0700으로 맞춘다
TEST_F(MatterControllerTest, InitializeCreatesPrivateStorageDirectory) {
    ASSERT_TRUE(fs::is_directory(storagePath_));
    EXPECT_EQ(fs::status(storagePath_).permissions() & fs::perms::all, fs::perms::owner_all);

    fs::permissions(storagePath_, fs::perms::owner_all | fs::perms::group_read | fs::perms::others_read);
    MatterController again(runner, fakePinParser, clock, kChipTool, configPath_, storagePath_);
    ASSERT_TRUE(again.Initialize());
    EXPECT_EQ(fs::status(storagePath_).permissions() & fs::perms::all, fs::perms::owner_all);
}

// 저장소 자리에 파일이 있으면 초기화 실패(chip-tool이 엉뚱한 곳을 쓰지 않게)
TEST_F(MatterControllerTest, InitializeFailsWhenStoragePathIsAFile) {
    const std::string filePath = (dir_ / "not-a-dir").string();
    std::ofstream(filePath) << "x";
    MatterController broken(runner, fakePinParser, clock, kChipTool, configPath_, filePath);
    EXPECT_FALSE(broken.Initialize());
}

// ---- 커미셔닝 ----

TEST_F(MatterControllerTest, CommissionPairsReadsSerialAndSavesMapping) {
    runner.respond = [](const std::vector<std::string>& sub) {
        if (startsWith(sub, {"pairing", "code-wifi"})) return FakeChipToolOutput::ok("Device commissioning completed with success");
        if (startsWith(sub, {"basicinformation"})) return FakeChipToolOutput::ok("SerialNumber: SN-NEW");
        return FakeChipToolOutput::ok("");
    };
    const auto outcome = controller->commission(CommissionRequest{"plug", kGoodCode, "home wifi", "p@ss w0rd"}, {}, kNotCancelled);
    ASSERT_TRUE(outcome.ok());
    EXPECT_EQ(outcome.value->deviceId, "SN-NEW");

    const auto calls = runner.callsSnapshot();
    ASSERT_GE(calls.size(), 2u);
    const auto& pairing = calls[0];
    const std::string nodeId = pairing.args[3];
    // 셸 없이 인자 하나씩: 공백이 든 SSID·비밀번호도 한 인자
    // 설정 코드를 그대로 넘기고(chip-tool이 해석), 고정 판별자·PIN 인자는 없다
    EXPECT_EQ(pairing.args, (std::vector<std::string>{kChipTool, "pairing", "code-wifi", nodeId, "str:home wifi", "str:p@ss w0rd",
                                                      kGoodCode, "--paa-trust-store-path",
                                                      "../paa_certs/paa-root-certs", "--storage-directory", storagePath_}));
    EXPECT_EQ(std::find(pairing.args.begin(), pairing.args.end(), "3830"), pairing.args.end());
    EXPECT_EQ(pairing.timeout, MatterController::kPairingTimeout);
    EXPECT_NE(std::find(pairing.secretsToMask.begin(), pairing.secretsToMask.end(), "p@ss w0rd"), pairing.secretsToMask.end());
    EXPECT_NE(std::find(pairing.secretsToMask.begin(), pairing.secretsToMask.end(), kGoodCode), pairing.secretsToMask.end());
    EXPECT_NE(std::find(pairing.secretsToMask.begin(), pairing.secretsToMask.end(), std::to_string(kGoodPin)), pairing.secretsToMask.end());
    EXPECT_EQ(calls[1].timeout, MatterController::kSlowCommandTimeout);  // 시리얼 읽기

    EXPECT_EQ(std::to_string(outcome.value->nodeId), nodeId);
    EXPECT_FALSE(controller->isPairing(std::stoull(nodeId)));
    controller->finalizeCommission(*outcome.value, true);  // 서버 등록이 확정된 뒤 매핑을 쓴다
    EXPECT_NE(readConfig().find("SN-NEW," + nodeId + "\n"), std::string::npos);
    EXPECT_TRUE(controller->sendCommand("SN-NEW", DeviceCommand::turnOn()));
    EXPECT_EQ(runner.callsSnapshot().back().args[3], nodeId);
}

// QR 내용("MT:…")도 그대로 code-wifi로 넘기고, QR 원문·PIN을 마스킹한다
TEST_F(MatterControllerTest, QrCodeIsPassedAsIsToCodeWifiAndMasked) {
    runner.applyRealMasking = true;
    runner.respond = [](const std::vector<std::string>& sub) {
        if (startsWith(sub, {"pairing", "code-wifi"})) {
            return FakeChipToolOutput::ok("payload " + kGoodQrCode + " pin " + std::to_string(kGoodPin) +
                                          "\nDevice commissioning completed with success");
        }
        if (startsWith(sub, {"basicinformation"})) return FakeChipToolOutput::ok("SerialNumber: SN-QR");
        return FakeChipToolOutput::ok("");
    };
    ::testing::internal::CaptureStdout();
    ::testing::internal::CaptureStderr();
    const auto outcome = controller->commission(CommissionRequest{"plug", kGoodQrCode, "ssid", "pw-123456"}, {}, kNotCancelled);
    const std::string log = ::testing::internal::GetCapturedStdout() + ::testing::internal::GetCapturedStderr();
    ASSERT_TRUE(outcome.ok());
    EXPECT_EQ(outcome.value->deviceId, "SN-QR");
    const auto pairing = runner.callsSnapshot().at(0);
    ASSERT_GE(pairing.args.size(), 7u);
    EXPECT_EQ(pairing.args[2], "code-wifi");
    EXPECT_EQ(pairing.args[6], kGoodQrCode);
    EXPECT_NE(std::find(pairing.secretsToMask.begin(), pairing.secretsToMask.end(), kGoodQrCode), pairing.secretsToMask.end());
    EXPECT_NE(std::find(pairing.secretsToMask.begin(), pairing.secretsToMask.end(), std::to_string(kGoodPin)), pairing.secretsToMask.end());
    EXPECT_EQ(log.find(kGoodQrCode), std::string::npos) << log;
    EXPECT_EQ(log.find(std::to_string(kGoodPin)), std::string::npos) << log;
}

// 14b-6 R4: 페어링이 실패하면 출력 끝을 로그에 남기는데, 거기에 든 수동 코드·QR 원문·PIN은 가려야 한다
TEST_F(MatterControllerTest, FailedPairingLogMasksManualAndQrCodesAndPin) {
    runner.applyRealMasking = true;
    for (const std::string& code : {kGoodCode, kGoodQrCode}) {
        runner.respond = [code](const std::vector<std::string>& sub) {
            if (startsWith(sub, {"pairing", "code-wifi"})) {
                return ProcessResult{1, "parsed payload " + code + " setup pin " + std::to_string(kGoodPin) + "\nOUTPUT_TAIL_MARK",
                                     false, false, false};
            }
            return FakeChipToolOutput::ok("");
        };
        ::testing::internal::CaptureStdout();
        ::testing::internal::CaptureStderr();
        const auto outcome = controller->commission(CommissionRequest{"plug", code, "ssid", "pw-123456"}, {}, kNotCancelled);
        const std::string log = ::testing::internal::GetCapturedStdout() + ::testing::internal::GetCapturedStderr();
        EXPECT_FALSE(outcome.ok()) << code;
        EXPECT_NE(log.find("OUTPUT_TAIL_MARK"), std::string::npos) << "실패 출력이 로그에 남아야 시험이 의미 있다";
        EXPECT_EQ(log.find(code), std::string::npos) << log;
        EXPECT_EQ(log.find(std::to_string(kGoodPin)), std::string::npos) << log;
    }
}

// 해석되지 않는 코드는 chip-tool을 부르지 않고 COMMISSION_FAILED
TEST_F(MatterControllerTest, UnparsableSetupCodeFailsWithoutRunningChipTool) {
    const auto outcome = controller->commission(CommissionRequest{"plug", "MT:BROKEN", "ssid", "pw"}, {}, kNotCancelled);
    ASSERT_FALSE(outcome.ok());
    EXPECT_EQ(outcome.error.code, ErrorCode::CommissionFailed);
    EXPECT_TRUE(runner.callsSnapshot().empty());
}

// ---- 13a-1 마스킹 목록·실패 로그 ----

namespace {
ProcessResult failedPairing(const std::string& output) { return ProcessResult{1, output, false, false, false}; }
}  // namespace

// SSID도 가리고(4바이트 이상), 빈 비밀번호는 목록에 넣지 않는다
TEST_F(MatterControllerTest, PairingMasksSsidAndSkipsEmptyValues) {
    runner.respond = [](const std::vector<std::string>&) { return failedPairing("fail"); };
    ASSERT_FALSE(controller->commission(CommissionRequest{"plug", kGoodCode, "home wifi", ""}, {}, kNotCancelled).ok());
    const auto secrets = runner.callsSnapshot().at(0).secretsToMask;
    EXPECT_EQ(secrets, (std::vector<std::string>{"home wifi", kGoodCode, std::to_string(kGoodPin)}));
}

// 3바이트 SSID는 가리지 않는다(공개 방송 값, 가리면 출력 전체가 망가짐)
TEST_F(MatterControllerTest, ShortSsidIsNotMasked) {
    runner.respond = [](const std::vector<std::string>&) { return failedPairing("fail"); };
    ASSERT_FALSE(controller->commission(CommissionRequest{"plug", kGoodCode, "abc", "password1"}, {}, kNotCancelled).ok());
    const auto secrets = runner.callsSnapshot().at(0).secretsToMask;
    EXPECT_EQ(std::count(secrets.begin(), secrets.end(), "abc"), 0);
    EXPECT_EQ(std::count(secrets.begin(), secrets.end(), "password1"), 1);
}

// 4바이트 미만 비밀번호는 가릴 수 없으므로 실패 출력을 로그에 남기지 않는다
TEST_F(MatterControllerTest, ShortPasswordOmitsFailureOutputFromLog) {
    runner.respond = [](const std::vector<std::string>&) { return failedPairing("OUTPUT_BODY_MARK pw=abc"); };
    testing::internal::CaptureStderr();
    ASSERT_FALSE(controller->commission(CommissionRequest{"plug", kGoodCode, "home wifi", "abc"}, {}, kNotCancelled).ok());
    const std::string log = testing::internal::GetCapturedStderr();
    EXPECT_EQ(log.find("OUTPUT_BODY_MARK"), std::string::npos) << log;
    EXPECT_NE(log.find("출력 생략: 짧은 비밀값"), std::string::npos) << log;
}

// 실패 로그는 (이미 마스킹된) 출력의 끝 4KiB만
TEST_F(MatterControllerTest, FailureLogKeepsOnlyLastFourKiB) {
    const std::string head = "HEAD_MARK" + std::string(10000, 'x');
    const std::string tail = std::string(4000, 'y') + "TAIL_MARK";
    runner.respond = [&](const std::vector<std::string>&) { return failedPairing(head + tail); };
    testing::internal::CaptureStderr();
    ASSERT_FALSE(controller->commission(CommissionRequest{"plug", kGoodCode, "home wifi", "password1"}, {}, kNotCancelled).ok());
    const std::string log = testing::internal::GetCapturedStderr();
    EXPECT_EQ(log.find("HEAD_MARK"), std::string::npos);
    EXPECT_NE(log.find("TAIL_MARK"), std::string::npos);
    EXPECT_NE(log.find("[앞부분 생략]"), std::string::npos);
    EXPECT_LT(log.size(), 4096u + 512u);
}

// 페어링·시리얼 읽기는 걸린 시간을 남기고, 제어 명령은 남기지 않는다. 로그에 인자(비밀값)는 없다
TEST_F(MatterControllerTest, SlowCommandsLogDurationWithoutArguments) {
    runner.respond = [](const std::vector<std::string>& sub) {
        if (startsWith(sub, {"pairing", "code-wifi"})) return FakeChipToolOutput::ok("Device commissioning completed with success");
        if (startsWith(sub, {"basicinformation"})) return FakeChipToolOutput::ok("SerialNumber: SN-NEW");
        return FakeChipToolOutput::ok("");
    };
    testing::internal::CaptureStdout();
    ASSERT_TRUE(controller->commission(CommissionRequest{"plug", kGoodCode, "home wifi", "password1"}, {}, kNotCancelled).ok());
    controller->sendCommand("SN-1", DeviceCommand::turnOn());
    const std::string log = testing::internal::GetCapturedStdout();
    EXPECT_NE(log.find("chip-tool pairing code-wifi 끝: 종료 코드 0, 걸린 시간 "), std::string::npos) << log;
    EXPECT_NE(log.find("chip-tool basicinformation read 끝: 종료 코드 0"), std::string::npos) << log;
    EXPECT_EQ(log.find("chip-tool onoff"), std::string::npos) << log;
    EXPECT_EQ(log.find("password1"), std::string::npos);
    EXPECT_EQ(log.find("home wifi"), std::string::npos);
}

// 등록 파일에만 있는(메모리와 어긋난) 노드 번호와 겹쳐도 페어링을 실제로 하고 시리얼을 ID로 돌려준다
TEST_F(MatterControllerTest, StaleRegistrationFileLineDoesNotSkipPairing) {
    const uint64_t now = static_cast<uint64_t>(std::time(nullptr));
    {
        std::ofstream out(configPath_, std::ios::app);
        for (uint64_t node = now; node < now + 120; ++node) out << "SN-STALE-" << node << "," << node << "\n";
    }
    runner.respond = [](const std::vector<std::string>& sub) {
        if (startsWith(sub, {"pairing", "code-wifi"})) return FakeChipToolOutput::ok("Device commissioning completed with success");
        if (startsWith(sub, {"basicinformation"})) return FakeChipToolOutput::ok("SerialNumber: SN-NEW");
        return FakeChipToolOutput::ok("");
    };
    const auto outcome = controller->commission(CommissionRequest{"plug", kGoodCode, "home wifi", "password1"}, {}, kNotCancelled);
    ASSERT_TRUE(outcome.ok());
    EXPECT_EQ(outcome.value->deviceId, "SN-NEW");
    const auto calls = subcommands();
    ASSERT_FALSE(calls.empty());
    EXPECT_TRUE(startsWith(calls[0], {"pairing", "code-wifi"}));
}

// ---- 13a-3 취소 플래그 ----

TEST_F(MatterControllerTest, CancelBeforePairingRunsNothing) {
    const std::atomic<bool> cancelled{true};
    const auto outcome = controller->commission(CommissionRequest{"plug", kGoodCode, "home wifi", "password1"}, {}, cancelled);
    EXPECT_EQ(outcome.error.code, ErrorCode::Cancelled);
    EXPECT_TRUE(runner.callsSnapshot().empty());
}

// 종료의 cancelAll로 페어링이 끊기면 실패가 아니라 취소이고, 시리얼 읽기·매핑 저장이 없다
TEST_F(MatterControllerTest, PairingCancelledByRunnerIsCancelledWithoutSerialRead) {
    runner.respond = [](const std::vector<std::string>&) { return ProcessResult{143, "", false, true, false}; };
    const auto before = readConfig();
    const auto outcome = controller->commission(CommissionRequest{"plug", kGoodCode, "home wifi", "password1"}, {}, kNotCancelled);
    EXPECT_EQ(outcome.error.code, ErrorCode::Cancelled);
    EXPECT_EQ(runner.callsSnapshot().size(), 1u);
    EXPECT_EQ(readConfig(), before);
}

// 페어링이 성공한 직후 종료가 시작돼도 시리얼을 읽지 않고 끝낸다
TEST_F(MatterControllerTest, CancelAfterPairingSkipsSerialReadAndMapping) {
    std::atomic<bool> cancelled{false};
    runner.respond = [&](const std::vector<std::string>& sub) {
        if (startsWith(sub, {"pairing", "code-wifi"})) {
            cancelled = true;
            return FakeChipToolOutput::ok("Device commissioning completed with success");
        }
        return FakeChipToolOutput::ok("SerialNumber: SN-NEW");
    };
    const auto before = readConfig();
    const auto outcome = controller->commission(CommissionRequest{"plug", kGoodCode, "home wifi", "password1"}, {}, cancelled);
    EXPECT_EQ(outcome.error.code, ErrorCode::Cancelled);
    EXPECT_EQ(runner.callsSnapshot().size(), 1u);
    EXPECT_EQ(readConfig(), before);
    EXPECT_FALSE(controller->sendCommand("SN-NEW", DeviceCommand::turnOn()));  // 매핑 없음
}

// ---- 13a-5 ----

// P1: 짧은 비밀번호("on")는 가리지 않아, 실제 마스킹을 거쳐도 성공 문구("…completed with success")가 남는다
TEST_F(MatterControllerTest, ShortSecretsDoNotBreakSuccessTextUnderRealMasking) {
    runner.applyRealMasking = true;
    runner.respond = [](const std::vector<std::string>& sub) {
        if (startsWith(sub, {"pairing", "code-wifi"})) return FakeChipToolOutput::ok("Device commissioning completed with success");
        if (startsWith(sub, {"basicinformation"})) return FakeChipToolOutput::ok("SerialNumber: SN-NEW");
        return FakeChipToolOutput::ok("");
    };
    const auto outcome = controller->commission(CommissionRequest{"plug", kGoodCode, "es", "on"}, {}, kNotCancelled);
    ASSERT_TRUE(outcome.ok());
    EXPECT_EQ(outcome.value->deviceId, "SN-NEW");
    const auto calls = runner.callsSnapshot();  // 임시 사본의 하위 참조를 range-for로 돌지 않게 변수에 담는다
    for (const auto& secret : calls.at(0).secretsToMask) EXPECT_GE(secret.size(), 4u) << secret;
}

// P6: 4KiB 로그 경계에 걸친 비밀값도 실제 마스킹 뒤 잘리므로 조각이 남지 않는다
TEST_F(MatterControllerTest, FourKiBLogBoundaryLeavesNoSecretFragmentUnderRealMasking) {
    runner.applyRealMasking = true;
    const std::string secret = "password1";
    // 끝 4096바이트가 비밀값 중간("pass|word1")에서 시작하도록 배치
    const std::string output = std::string(5000, 'x') + secret.substr(0) + std::string(4096 - 5, 'y');
    runner.respond = [&](const std::vector<std::string>&) { return failedPairing(output); };
    testing::internal::CaptureStderr();
    ASSERT_FALSE(controller->commission(CommissionRequest{"plug", kGoodCode, "home wifi", secret}, {}, kNotCancelled).ok());
    const std::string log = testing::internal::GetCapturedStderr();
    EXPECT_EQ(log.find("word1"), std::string::npos) << "비밀값 조각";
    EXPECT_EQ(log.find("pass"), std::string::npos);
}

// P2: 페어링 뒤 시리얼 읽기가 종료로 끊기면 UNKNOWN_SERIAL로 등록하지 않고 취소, 매핑·파일 불변
TEST_F(MatterControllerTest, SerialReadCancelledByShutdownRegistersNothing) {
    runner.respond = [](const std::vector<std::string>& sub) {
        if (startsWith(sub, {"pairing", "code-wifi"})) return FakeChipToolOutput::ok("Device commissioning completed with success");
        return ProcessResult{143, "", false, true, false};  // 시리얼 읽기가 cancelAll로 끊김
    };
    const auto before = readConfig();
    testing::internal::CaptureStderr();
    const auto outcome = controller->commission(CommissionRequest{"plug", kGoodCode, "home wifi", "password1"}, {}, kNotCancelled);
    const std::string log = testing::internal::GetCapturedStderr();
    EXPECT_EQ(outcome.error.code, ErrorCode::Cancelled);
    EXPECT_EQ(readConfig(), before);
    EXPECT_EQ(readConfig().find("UNKNOWN_SERIAL"), std::string::npos);
    EXPECT_NE(log.find("기기 fabric에 노드"), std::string::npos) << log;
}

// P2: 시리얼 읽기 도중 취소 플래그가 서도 같다(시리얼을 읽었어도 저장하지 않음)
TEST_F(MatterControllerTest, CancelFlagDuringSerialReadRegistersNothing) {
    std::atomic<bool> cancelled{false};
    runner.respond = [&](const std::vector<std::string>& sub) {
        if (startsWith(sub, {"pairing", "code-wifi"})) return FakeChipToolOutput::ok("Device commissioning completed with success");
        cancelled = true;
        return FakeChipToolOutput::ok("SerialNumber: SN-NEW");
    };
    const auto before = readConfig();
    const auto outcome = controller->commission(CommissionRequest{"plug", kGoodCode, "home wifi", "password1"}, {}, cancelled);
    EXPECT_EQ(outcome.error.code, ErrorCode::Cancelled);
    EXPECT_EQ(readConfig(), before);
    EXPECT_FALSE(controller->sendCommand("SN-NEW", DeviceCommand::turnOn()));
}

// P6: unpair도 걸린 시간을 남긴다
TEST_F(MatterControllerTest, UnpairLogsDuration) {
    testing::internal::CaptureStdout();
    controller->removeDeviceRegistration("SN-1");
    const std::string log = testing::internal::GetCapturedStdout();
    EXPECT_NE(log.find("chip-tool pairing unpair 끝: 종료 코드 0, 걸린 시간 "), std::string::npos) << log;
}

TEST_F(MatterControllerTest, BadSetupCodeFailsWithoutRunningChipTool) {
    const auto outcome = controller->commission(CommissionRequest{"plug", "000", "ssid", "pw"}, {}, kNotCancelled);
    EXPECT_EQ(outcome.error.code, ErrorCode::CommissionFailed);
    EXPECT_TRUE(runner.callsSnapshot().empty());
}

// G7: 페어링 도중 예외가 나도 "페어링 중" 표시가 풀린다
TEST_F(MatterControllerTest, PairingFlagIsClearedEvenWhenRunnerThrows) {
    std::atomic<uint64_t> seenNodeId{0};
    runner.respond = [&](const std::vector<std::string>& sub) -> ProcessResult {
        seenNodeId = std::stoull(sub[2]);
        EXPECT_TRUE(controller->isPairing(seenNodeId));  // 실행 중에는 페어링 중(러너는 락 밖에서 불린다)
        throw std::runtime_error("runner failure");
    };
    EXPECT_THROW(controller->commission(CommissionRequest{"plug", kGoodCode, "ssid", "pw"}, {}, kNotCancelled), std::runtime_error);
    ASSERT_NE(seenNodeId.load(), 0u);
    EXPECT_FALSE(controller->isPairing(seenNodeId));
}

// G7: 같은 순간 여러 커미셔닝도 서로 다른 노드 ID를 받고, 이미 쓰는 번호는 피한다
TEST_F(MatterControllerTest, ConcurrentCommissionsGetDistinctNodeIds) {
    DeadlockWatchdog watchdog(std::chrono::seconds(30));
    std::mutex seenMutex;
    std::vector<std::string> pairingNodeIds;
    runner.respond = [&](const std::vector<std::string>& sub) {
        if (startsWith(sub, {"pairing", "code-wifi"})) {
            {
                std::lock_guard<std::mutex> lock(seenMutex);
                pairingNodeIds.push_back(sub[2]);
            }
            std::this_thread::sleep_for(20ms);
            return FakeChipToolOutput::ok("Device commissioning completed with success");
        }
        if (startsWith(sub, {"basicinformation"})) return FakeChipToolOutput::ok("SerialNumber: SN-" + sub[3]);
        return FakeChipToolOutput::ok("");
    };
    std::vector<std::thread> workers;
    for (int i = 0; i < 6; ++i) {
        workers.emplace_back([&] {
            EXPECT_TRUE(controller->commission(CommissionRequest{"plug", kGoodCode, "ssid", "pw"}, {}, kNotCancelled).ok());
        });
    }
    for (auto& worker : workers) worker.join();

    std::set<std::string> unique(pairingNodeIds.begin(), pairingNodeIds.end());
    EXPECT_EQ(unique.size(), pairingNodeIds.size());
    EXPECT_EQ(unique.count("101"), 0u);
    EXPECT_EQ(unique.count("102"), 0u);
}

// ---- 해제 ----

TEST_F(MatterControllerTest, UnpairRemovesMappingAndFileLineThenRunsUnpairWithSlowTimeout) {
    EXPECT_TRUE(controller->unpairDevice("SN-1"));

    // 반환 시점에 chip-tool 호출이 이미 끝나 있다(기다릴 필요 없음)
    EXPECT_EQ(readConfig(), "SN-2,102\n");
    const auto calls = runner.callsSnapshot();
    ASSERT_EQ(calls.size(), 1u);
    EXPECT_EQ(calls[0].args, (std::vector<std::string>{kChipTool, "pairing", "unpair", "101", "--storage-directory", storagePath_}));
    EXPECT_EQ(calls[0].timeout, MatterController::kSlowCommandTimeout);
    EXPECT_EQ(controller->readEnergy("SN-1").error.code, ErrorCode::DeviceNotFound);  // 매핑도 사라짐
}

// 오프라인 기기: chip-tool이 시간 초과면 등록 정보는 정리하되 false(기기 쪽 해제 실패)
TEST_F(MatterControllerTest, UnpairOfOfflineDeviceReturnsFalseButCleansUp) {
    runner.respond = [](const std::vector<std::string>&) { return FakeChipToolOutput::timeout(); };

    EXPECT_FALSE(controller->unpairDevice("SN-1"));

    EXPECT_EQ(runner.callsSnapshot().size(), 1u);
    EXPECT_EQ(readConfig(), "SN-2,102\n");
}

// 성공은 종료 코드 0뿐이다. 출력에 Error 같은 단어가 있어도 코드가 0이면 성공
TEST_F(MatterControllerTest, UnpairSucceedsOnExitCodeZeroEvenIfOutputMentionsError) {
    runner.respond = [](const std::vector<std::string>&) {
        return ProcessResult{0, "Error: harmless Timeout text", false, false, false};
    };
    EXPECT_TRUE(controller->unpairDevice("SN-1"));
}

TEST_F(MatterControllerTest, UnpairFailsOnNonZeroExitCode) {
    runner.respond = [](const std::vector<std::string>&) { return ProcessResult{1, "CHIP_NO_ERROR", false, false, false}; };
    EXPECT_FALSE(controller->unpairDevice("SN-1"));
}

// 종료 중(cancelAll 뒤)에는 러너가 바로 취소 결과를 돌려주므로 unpair도 즉시 끝난다
TEST_F(MatterControllerTest, UnpairAfterCancelAllReturnsImmediately) {
    runner.respond = [this](const std::vector<std::string>&) {
        return runner.cancelled ? ProcessResult{-1, "", false, true, false} : FakeChipToolOutput::ok("");
    };
    runner.cancelAll();

    const auto begin = std::chrono::steady_clock::now();
    EXPECT_FALSE(controller->unpairDevice("SN-2"));

    EXPECT_LT(std::chrono::steady_clock::now() - begin, std::chrono::seconds(1));
    EXPECT_EQ(readConfig(), "SN-1,101\n");
}

// G8: 매핑이 없는 시리얼은 0번 노드에 unpair를 보내지 않는다
TEST_F(MatterControllerTest, UnpairOfUnknownSerialRunsNothing) {
    EXPECT_FALSE(controller->unpairDevice("NOPE"));
    EXPECT_TRUE(runner.callsSnapshot().empty());
    EXPECT_EQ(readConfig(), "SN-1,101\nSN-2,102\n");
}

// ---- 락(G12, TSan 빌드에서 의미가 크다) ----

// 러너는 MatterController의 락을 쥐지 않은 상태에서 불린다: 러너 안에서 다시 상태를 물어도 멈추지 않는다
TEST_F(MatterControllerTest, RunnerIsCalledWithoutHoldingControllerLocks) {
    DeadlockWatchdog watchdog(std::chrono::seconds(10));
    runner.respond = [&](const std::vector<std::string>& sub) {
        if (startsWith(sub, {"onoff", "on"})) {
            controller->isPairing(101);                          // stateMutex_
            controller->readEnergy("NOPE");                      // stateMutex_(매핑 조회)
        }
        return FakeChipToolOutput::ok("Data = true");
    };
    EXPECT_TRUE(controller->sendCommand("SN-1", DeviceCommand::turnOn()));
}

TEST_F(MatterControllerTest, ConcurrentControlReadEnergyCommissionAndUnpairAreRaceFree) {
    DeadlockWatchdog watchdog(std::chrono::seconds(60));
    runner.respond = [](const std::vector<std::string>& sub) {
        if (startsWith(sub, {"pairing", "code-wifi"})) return FakeChipToolOutput::ok("Device commissioning completed with success");
        if (startsWith(sub, {"basicinformation"})) return FakeChipToolOutput::ok("SerialNumber: SN-" + sub[3]);
        if (startsWith(sub, {"electricalpowermeasurement"})) return FakeChipToolOutput::ok("ActivePower: 10");
        if (startsWith(sub, {"electricalenergymeasurement"})) return FakeChipToolOutput::ok("Energy: 20");
        if (startsWith(sub, {"onoff", "read"})) return FakeChipToolOutput::ok("Data = true");
        return FakeChipToolOutput::ok("");
    };
    constexpr int kIterations = 40;
    std::atomic<bool> start{false};
    auto waitStart = [&] { while (!start) std::this_thread::yield(); };
    std::vector<std::thread> workers;
    workers.emplace_back([&] { waitStart(); for (int i = 0; i < kIterations; ++i) controller->sendCommand(i % 2 ? "SN-1" : "SN-2", i % 2 ? DeviceCommand::turnOn() : DeviceCommand::turnOff()); });
    workers.emplace_back([&] { waitStart(); for (int i = 0; i < kIterations; ++i) controller->readDeviceState("SN-2", i % 2 == 0); });
    workers.emplace_back([&] { waitStart(); for (int i = 0; i < kIterations; ++i) controller->readEnergy("SN-1"); });
    workers.emplace_back([&] {
        waitStart();
        for (int i = 0; i < kIterations / 4; ++i) {
            auto outcome = controller->commission(CommissionRequest{"plug", kGoodCode, "ssid", "pw"}, {}, kNotCancelled);
            if (outcome.ok()) {
                controller->unpairDevice(outcome.value->deviceId);
            }
        }
    });
    start = true;
    for (auto& worker : workers) worker.join();

    // 처음 두 기기는 그대로, 새로 등록·해제한 기기는 파일에 남지 않는다
    EXPECT_EQ(readConfig(), "SN-1,101\nSN-2,102\n");
}

// ---- 8c: 실행 결과(ProcessResult)를 판정에 쓴다 ----

// 시간 초과·비정상 종료면 출력에 성공 표지가 있어도 실패이고 오프라인으로 본다
TEST_F(MatterControllerTest, TimeoutOrAbnormalExitIsFailureEvenWithSuccessMarker) {
    runner.respond = [](const std::vector<std::string>&) { return ProcessResult{128 + 15, "CHIP_NO_ERROR", true, false, false}; };
    EXPECT_FALSE(controller->sendCommand("SN-1", DeviceCommand::turnOn()));
    EXPECT_EQ(controller->readDeviceState("SN-1", false), "OFFLINE");  // 오프라인 명부에 들어감(실행 생략)
    EXPECT_EQ(runner.callsSnapshot().size(), 2u);

    runner.respond = [](const std::vector<std::string>&) { return ProcessResult{1, "CHIP_NO_ERROR\nData = true", false, false, false}; };
    EXPECT_EQ(controller->readDeviceState("SN-2", true), "OFFLINE");
}

// 취소(서버 종료 등)는 실패지만 기기를 오프라인으로 표시하지 않는다
TEST_F(MatterControllerTest, CancelledRunFailsWithoutMarkingOffline) {
    runner.respond = [](const std::vector<std::string>&) { return ProcessResult{-1, "", false, true, false}; };
    EXPECT_FALSE(controller->sendCommand("SN-1", DeviceCommand::turnOn()));
    EXPECT_EQ(controller->readDeviceState("SN-1", false), "UNKNOWN");  // 명부에 없어 실제로 실행됨
    EXPECT_EQ(runner.callsSnapshot().size(), 2u);
}

// ---- 14b-2: chip-tool은 한 번에 하나(저장소를 함께 쓰므로) ----

// 제어·조회·등록·해제를 동시에 불러도 러너는 한 번에 하나만 돈다
TEST_F(MatterControllerTest, ChipToolRunsOneAtATimeUnderConcurrentCalls) {
    DeadlockWatchdog watchdog(std::chrono::seconds(60));
    runner.respond = [](const std::vector<std::string>& sub) {
        std::this_thread::sleep_for(2ms);  // 겹칠 틈을 만든다
        if (startsWith(sub, {"pairing", "code-wifi"})) return FakeChipToolOutput::ok("Device commissioning completed with success");
        if (startsWith(sub, {"basicinformation"})) return FakeChipToolOutput::ok("SerialNumber: SN-" + sub[3]);
        if (startsWith(sub, {"onoff", "read"})) return FakeChipToolOutput::ok("Data = true");
        return FakeChipToolOutput::ok("");
    };
    std::vector<std::thread> workers;
    workers.emplace_back([&] { for (int i = 0; i < 20; ++i) controller->sendCommand("SN-1", i % 2 ? DeviceCommand::turnOn() : DeviceCommand::turnOff()); });
    workers.emplace_back([&] { for (int i = 0; i < 20; ++i) controller->readDeviceState("SN-2", true); });
    workers.emplace_back([&] { for (int i = 0; i < 10; ++i) controller->readEnergy("SN-1"); });
    workers.emplace_back([&] {
        for (int i = 0; i < 3; ++i) {
            auto outcome = controller->commission(CommissionRequest{"plug", kGoodCode, "ssid", "pw"}, {}, kNotCancelled);
            if (outcome.ok()) controller->unpairDevice(outcome.value->deviceId);
        }
    });
    for (auto& worker : workers) worker.join();
    // 페어링·시리얼(긴 명령) 동안의 짧은 명령은 기다리지 않고 건너뛰므로 실행 수는 매번 다르다(14b-6 R2).
    // 그래서 개수 대신 "긴 명령과 짧은 명령이 모두 실제로 돌았다"를 확인한다
    std::size_t pairings = 0, shortCommands = 0;
    for (const auto& sub : subcommands()) {
        if (startsWith(sub, {"pairing", "code-wifi"})) ++pairings;
        if (startsWith(sub, {"onoff"}) || startsWith(sub, {"electricalpowermeasurement"})) ++shortCommands;
    }
    EXPECT_EQ(pairings, 3u);
    EXPECT_GT(shortCommands, 0u);
    EXPECT_EQ(runner.maxRunning.load(), 1);
}

// 페어링(긴 명령)이 도는 동안 짧은 명령과 E4의 unpair는 기다리지 않고 바로 건너뛴다(오프라인 표시 없음).
// 호출자가 전력 락·등록 락·HTTP 작업 스레드를 쥐고 있어 오래 기다리면 다른 요청까지 막히기 때문이다
TEST_F(MatterControllerTest, ShortCommandAndUnpairDoNotWaitBehindPairingAndAreNotMarkedOffline) {
    DeadlockWatchdog watchdog(std::chrono::seconds(60));
    std::promise<void> releasePairing;
    std::shared_future<void> pairingReleased = releasePairing.get_future().share();
    runner.respond = [pairingReleased](const std::vector<std::string>& sub) {
        if (startsWith(sub, {"pairing", "code-wifi"})) {
            pairingReleased.wait();
            return FakeChipToolOutput::ok("Device commissioning completed with success");
        }
        if (startsWith(sub, {"basicinformation"})) return FakeChipToolOutput::ok("SerialNumber: SN-NEW");
        if (startsWith(sub, {"onoff", "read"})) return FakeChipToolOutput::ok("Data = true");
        return FakeChipToolOutput::ok("");
    };
    auto commissioning = std::async(std::launch::async, [&] {
        return controller->commission(CommissionRequest{"plug", kGoodCode, "ssid", "pw"}, {}, kNotCancelled).ok();
    });
    while (runner.running.load() == 0) std::this_thread::sleep_for(1ms);

    ::testing::internal::CaptureStderr();
    const auto started = std::chrono::steady_clock::now();
    EXPECT_EQ(controller->trySendCommand("SN-1", DeviceCommand::turnOn()), SendOutcome::Busy);
    EXPECT_FALSE(controller->unpairDevice("SN-2"));  // 매핑은 정리되고 기기 쪽 해제만 실패(unpaired:false)
    const auto waited = std::chrono::steady_clock::now() - started;
    const std::string log = ::testing::internal::GetCapturedStderr();
    EXPECT_LT(waited, 1s);
    EXPECT_NE(log.find("chip-tool 사용 중"), std::string::npos) << log;
    EXPECT_EQ(log.find("통신 에러/오프라인"), std::string::npos) << log;

    releasePairing.set_value();
    EXPECT_TRUE(commissioning.get());
    EXPECT_EQ(readConfig().find("SN-2,"), std::string::npos);
    // 오프라인 명부에 없으므로 자동 조회도 실제로 실행된다
    EXPECT_EQ(controller->readDeviceState("SN-1", false), "ON");
    EXPECT_EQ(runner.maxRunning.load(), 1);
}

// ---- 등록 정보 백업 ----

TEST_F(MatterControllerTest, CopyRegistrationCopiesStorageAndMappingAsOwnerOnly) {
    std::ofstream(fs::path(storagePath_) / "chip_tool_config.ini") << "fabric";
    fs::permissions(configPath_, fs::perms::owner_all | fs::perms::group_read | fs::perms::others_read);
    const fs::path destination = dir_ / "copy";
    fs::create_directories(destination);

    ASSERT_EQ(controller->copyRegistrationTo(destination), CopyOutcome::Copied);

    std::ifstream storageFile(destination / "chip-tool" / "chip_tool_config.ini");
    std::string storageText;
    std::getline(storageFile, storageText);
    EXPECT_EQ(storageText, "fabric");
    std::ifstream mappingFile(destination / "registered_devices.txt");
    std::stringstream mappingText;
    mappingText << mappingFile.rdbuf();
    EXPECT_EQ(mappingText.str(), readConfig());
    const auto ownerFile = fs::perms::owner_read | fs::perms::owner_write;
    EXPECT_EQ(fs::status(destination / "chip-tool").permissions(), fs::perms::owner_all);
    EXPECT_EQ(fs::status(destination / "chip-tool" / "chip_tool_config.ini").permissions(), ownerFile);
    EXPECT_EQ(fs::status(destination / "registered_devices.txt").permissions(), ownerFile);
}

// chip-tool이 저장소를 쓰는 동안에는 기다리지도 복사하지도 않는다
TEST_F(MatterControllerTest, CopyRegistrationIsBusyWhileChipToolRuns) {
    DeadlockWatchdog watchdog(std::chrono::seconds(30));
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
    runner.respond = [released](const std::vector<std::string>&) {
        released.wait();
        return FakeChipToolOutput::ok("Data = true");
    };
    auto reading = std::async(std::launch::async, [&] { return controller->readDeviceState("SN-1", true); });
    while (runner.running.load() == 0) std::this_thread::sleep_for(1ms);

    const fs::path destination = dir_ / "copy";
    fs::create_directories(destination);
    EXPECT_EQ(controller->copyRegistrationTo(destination), CopyOutcome::Busy);
    EXPECT_TRUE(fs::is_empty(destination));

    release.set_value();
    EXPECT_EQ(reading.get(), "ON");
    EXPECT_EQ(controller->copyRegistrationTo(destination), CopyOutcome::Copied);
}

// 14b-6 R9: 짧은 명령끼리는 상한(생성자 주입, 여기서는 100ms)까지만 기다리고 busy로 건너뛴다
TEST_F(MatterControllerTest, ShortCommandGivesUpAfterInjectedWaitLimitBehindAnotherShortCommand) {
    DeadlockWatchdog watchdog(std::chrono::seconds(30));
    MatterController quick(runner, fakePinParser, clock, kChipTool, configPath_, storagePath_, std::chrono::milliseconds(100));
    ASSERT_TRUE(quick.Initialize());
    runner.respond = [](const std::vector<std::string>& sub) {
        std::this_thread::sleep_for(600ms);
        if (startsWith(sub, {"onoff", "read"})) return FakeChipToolOutput::ok("Data = true");
        return FakeChipToolOutput::ok("");
    };
    auto first = std::async(std::launch::async, [&] { return quick.readDeviceState("SN-1", true); });
    while (runner.running.load() == 0) std::this_thread::sleep_for(1ms);
    const auto started = std::chrono::steady_clock::now();
    EXPECT_EQ(quick.trySendCommand("SN-2", DeviceCommand::turnOn()), SendOutcome::Busy);
    const auto waited = std::chrono::steady_clock::now() - started;
    EXPECT_GE(waited, 90ms);
    EXPECT_LT(waited, 500ms);
    EXPECT_EQ(first.get(), "ON");
}

// 14b-6 R6: 종료(cancelAll) 때 차례를 기다리던 긴 명령은 앞 실행이 끝나자마자 러너가 거부해 바로 돌아온다
TEST_F(MatterControllerTest, WaitingCommissionReturnsCancelledRightAfterCancelAll) {
    DeadlockWatchdog watchdog(std::chrono::seconds(30));
    std::promise<void> releaseFirst;
    std::shared_future<void> firstReleased = releaseFirst.get_future().share();
    std::atomic<int> pairings{0};
    runner.respond = [&, firstReleased](const std::vector<std::string>& sub) {
        // 실제 러너처럼 cancelAll 뒤의 실행은 시작하지 않고 취소로 끝낸다
        if (runner.cancelled) return ProcessResult{-1, "", false, true, false};
        if (startsWith(sub, {"pairing", "code-wifi"}) && ++pairings == 1) {
            firstReleased.wait();
            return ProcessResult{-1, "", false, true, false};  // cancelAll이 끊은 첫 페어링
        }
        return FakeChipToolOutput::ok("");
    };
    auto first = std::async(std::launch::async, [&] {
        return controller->commission(CommissionRequest{"plug", kGoodCode, "ssid", "pw"}, {}, kNotCancelled);
    });
    while (runner.running.load() == 0) std::this_thread::sleep_for(1ms);
    auto second = std::async(std::launch::async, [&] {
        return controller->commission(CommissionRequest{"plug", kGoodCode, "ssid", "pw"}, {}, kNotCancelled);
    });
    std::this_thread::sleep_for(100ms);  // 두 번째가 차례를 기다리는 중
    EXPECT_EQ(second.wait_for(0ms), std::future_status::timeout);
    runner.cancelAll();
    releaseFirst.set_value();
    const auto started = std::chrono::steady_clock::now();
    const auto firstOutcome = first.get();
    const auto secondOutcome = second.get();
    EXPECT_LT(std::chrono::steady_clock::now() - started, 2s);
    ASSERT_FALSE(firstOutcome.ok());
    ASSERT_FALSE(secondOutcome.ok());
    EXPECT_EQ(firstOutcome.error.code, ErrorCode::Cancelled);
    EXPECT_EQ(secondOutcome.error.code, ErrorCode::Cancelled);
    EXPECT_EQ(runner.maxRunning.load(), 1);
}

// 짧은 명령끼리는 차례를 기다렸다가 실행한다(앞 명령이 끝나면 바로)
TEST_F(MatterControllerTest, ShortCommandsWaitForEachOtherAndBothRun) {
    DeadlockWatchdog watchdog(std::chrono::seconds(30));
    runner.respond = [](const std::vector<std::string>& sub) {
        std::this_thread::sleep_for(300ms);
        if (startsWith(sub, {"onoff", "read"})) return FakeChipToolOutput::ok("Data = true");
        return FakeChipToolOutput::ok("");
    };
    auto first = std::async(std::launch::async, [&] { return controller->readDeviceState("SN-1", true); });
    while (runner.running.load() == 0) std::this_thread::sleep_for(1ms);
    EXPECT_EQ(controller->trySendCommand("SN-2", DeviceCommand::turnOn()), SendOutcome::Sent);
    EXPECT_EQ(first.get(), "ON");
    EXPECT_EQ(runner.maxRunning.load(), 1);
}

TEST_F(MatterControllerTest, PairingTimeoutWithSuccessTextIsFailureAndSavesNothing) {
    runner.respond = [](const std::vector<std::string>& sub) {
        if (startsWith(sub, {"pairing", "code-wifi"})) return ProcessResult{128 + 15, "Device commissioning completed with success", true, false, false};
        return FakeChipToolOutput::ok("SerialNumber: SN-NEW");
    };
    EXPECT_FALSE(controller->commission(CommissionRequest{"plug", kGoodCode, "ssid", "pw"}, {}, kNotCancelled).ok());
    EXPECT_EQ(readConfig(), "SN-1,101\nSN-2,102\n");
    EXPECT_EQ(runner.callsSnapshot().size(), 1u);  // 시리얼 읽기로 넘어가지 않음
}

// 매핑 없는 시리얼은 제어·상태 읽기도 chip-tool을 실행하지 않는다
TEST_F(MatterControllerTest, UnknownSerialControlAndStateRunNothing) {
    EXPECT_FALSE(controller->sendCommand("NOPE", DeviceCommand::turnOn()));
    EXPECT_EQ(controller->readDeviceState("NOPE", true), "UNKNOWN");
    EXPECT_TRUE(runner.callsSnapshot().empty());
}

// 등록 파일 쓰기는 같은 시리얼 줄을 하나로 바꾸고, 임시 파일을 남기지 않는다
TEST_F(MatterControllerTest, RegistrationWriteReplacesSameSerialAndLeavesNoTempFile) {
    runner.respond = [](const std::vector<std::string>& sub) {
        if (startsWith(sub, {"pairing", "code-wifi"})) return FakeChipToolOutput::ok("Device commissioning completed with success");
        return FakeChipToolOutput::ok("SerialNumber: SN-1");  // 이미 101로 등록된 시리얼이 다시 페어링됨
    };
    const auto outcome = controller->commission(CommissionRequest{"plug", kGoodCode, "ssid", "pw"}, {}, kNotCancelled);
    ASSERT_TRUE(outcome.ok());
    const std::string nodeId = runner.callsSnapshot()[0].args[3];
    controller->finalizeCommission(*outcome.value, true);

    EXPECT_EQ(readConfig(), "SN-2,102\nSN-1," + nodeId + "\n");
    EXPECT_FALSE(fs::exists(configPath_ + ".tmp"));
}

// ---- 13b-2: 매핑·등록 파일은 서버 등록이 확정된 뒤에만 쓴다 ----

namespace {
ProcessResult pairAs(const std::vector<std::string>& sub, const std::string& serial) {
    if (startsWith(sub, {"pairing", "code-wifi"})) return FakeChipToolOutput::ok("Device commissioning completed with success");
    if (startsWith(sub, {"basicinformation"})) return FakeChipToolOutput::ok("SerialNumber: " + serial);
    return FakeChipToolOutput::ok("");
}
}  // namespace

TEST_F(MatterControllerTest, CommissionReturnsNodeButWritesMappingOnlyWhenAccepted) {
    runner.respond = [](const std::vector<std::string>& sub) { return pairAs(sub, "SN-NEW"); };
    const auto outcome = controller->commission(CommissionRequest{"plug", kGoodCode, "ssid", "pw"}, {}, kNotCancelled);
    ASSERT_TRUE(outcome.ok());
    EXPECT_EQ(std::to_string(outcome.value->nodeId), runner.callsSnapshot()[0].args[3]);
    EXPECT_EQ(controller->readEnergy("SN-NEW").error.code, ErrorCode::DeviceNotFound);  // 아직 매핑 없음
    EXPECT_EQ(readConfig(), "SN-1,101\nSN-2,102\n");

    controller->finalizeCommission(*outcome.value, true);

    EXPECT_EQ(readConfig(), "SN-1,101\nSN-2,102\nSN-NEW," + std::to_string(outcome.value->nodeId) + "\n");
    EXPECT_TRUE(controller->sendCommand("SN-NEW", DeviceCommand::turnOn()));
}

// 활성 시리얼을 다시 페어링했을 때 거절하면 새 노드만 unpair하고 기존 매핑(101)은 그대로다
TEST_F(MatterControllerTest, DeclinedCommissionUnpairsOnlyNewNodeAndKeepsExistingMapping) {
    runner.respond = [](const std::vector<std::string>& sub) { return pairAs(sub, "SN-1"); };
    const auto outcome = controller->commission(CommissionRequest{"plug", kGoodCode, "ssid", "pw"}, {}, kNotCancelled);
    ASSERT_TRUE(outcome.ok());
    const std::string newNode = std::to_string(outcome.value->nodeId);

    controller->finalizeCommission(*outcome.value, false);

    int unpairCount = 0;
    for (const auto& sub : subcommands()) {
        if (!startsWith(sub, {"pairing", "unpair"})) continue;
        ++unpairCount;
        EXPECT_EQ(sub[2], newNode);
    }
    EXPECT_EQ(unpairCount, 1);
    EXPECT_EQ(readConfig(), "SN-1,101\nSN-2,102\n");
    EXPECT_TRUE(controller->sendCommand("SN-1", DeviceCommand::turnOn()));
    EXPECT_EQ(subcommands().back()[2], "101");
}

// Q1: 페어링 시간 초과는 E8 COMMISSION_TIMEOUT으로 나가도록 CommissionTimeout
TEST_F(MatterControllerTest, PairingTimeoutIsCommissionTimeout) {
    runner.respond = [](const std::vector<std::string>& sub) {
        if (startsWith(sub, {"pairing", "code-wifi"})) return ProcessResult{128 + 15, "partial output", true, false, false};
        return FakeChipToolOutput::ok("");
    };
    const auto outcome = controller->commission(CommissionRequest{"plug", kGoodCode, "ssid", "pw"}, {}, kNotCancelled);
    ASSERT_FALSE(outcome.ok());
    EXPECT_EQ(outcome.error.code, ErrorCode::CommissionTimeout);

    runner.respond = [](const std::vector<std::string>&) { return ProcessResult{1, "error", false, false, false}; };
    EXPECT_EQ(controller->commission(CommissionRequest{"plug", kGoodCode, "ssid", "pw"}, {}, kNotCancelled).error.code,
              ErrorCode::CommissionFailed);  // 시간 초과가 아닌 실패는 그대로
}

TEST_F(MatterControllerTest, FinalizeWithoutNodeDoesNothing) {
    controller->finalizeCommission(CommissionOutcome{"SN-1"}, false);
    controller->finalizeCommission(CommissionOutcome{"SN-X"}, true);
    EXPECT_TRUE(runner.callsSnapshot().empty());
    EXPECT_EQ(readConfig(), "SN-1,101\nSN-2,102\n");
}

class MatterRegistrationFlowTest : public MatterControllerTest {
protected:
    void SetUp() override {
        MatterControllerTest::SetUp();
        ASSERT_TRUE(database.init(":memory:"));
        manager.registerDriver(ProtocolType::MATTER, controller.get());
        ASSERT_TRUE(manager.addDevice("SN-1", "plug", ProtocolType::MATTER, {}));
    }
    Result<RegisterOutcome> commissionAndRegister() {
        const auto outcome = controller->commission(CommissionRequest{"plug", kGoodCode, "ssid", "pw"}, {}, kNotCancelled);
        if (!outcome.ok()) return Result<RegisterOutcome>::failure(outcome.error.code, outcome.error.message);
        lastNode = outcome.value->nodeId;
        return manager.registerCommissioned(ProtocolType::MATTER, *outcome.value, "plug", {});
    }
    DatabaseManager database;
    DriverManager deviceDrivers;
    FakeClock clock;
    DelayedCommandScheduler scheduler{clock};
    DeviceManager manager{database, deviceDrivers, scheduler, clock};
    uint64_t lastNode = 0;
};

// 활성 기기(같은 시리얼) 재페어링: ALREADY_REGISTERED, 매핑·파일·DB 그대로, 새 노드만 unpair
TEST_F(MatterRegistrationFlowTest, RepairingActiveSerialIsAlreadyRegisteredAndKeepsMapping) {
    runner.respond = [](const std::vector<std::string>& sub) { return pairAs(sub, "SN-1"); };

    const auto registered = commissionAndRegister();

    EXPECT_EQ(registered.error.code, ErrorCode::AlreadyRegistered);
    EXPECT_EQ(readConfig(), "SN-1,101\nSN-2,102\n");
    EXPECT_EQ(subcommands().back(), (std::vector<std::string>{"pairing", "unpair", std::to_string(lastNode),
                                                              "--storage-directory", storagePath_}));
}

// M4·R6: 삭제의 unpair(101)가 늦게 끝나도 재등록한 새 노드 매핑이 살아 있다
TEST_F(MatterRegistrationFlowTest, SlowUnpairOfDeletedSerialDoesNotRemoveNewNode) {
    DeadlockWatchdog watchdog(10s);
    std::promise<void> unpairStarted;
    std::promise<void> releasePromise;
    std::shared_future<void> releaseUnpair = releasePromise.get_future().share();
    std::atomic<bool> startedOnce{false};
    runner.respond = [&](const std::vector<std::string>& sub) {
        if (startsWith(sub, {"pairing", "unpair", "101"})) {
            if (!startedOnce.exchange(true)) unpairStarted.set_value();
            releaseUnpair.wait();
        }
        return pairAs(sub, "SN-1");
    };
    std::thread remover([&] { EXPECT_TRUE(manager.removeDevice("SN-1").ok()); });
    unpairStarted.get_future().wait();
    auto registered = std::async(std::launch::async, [&] { return commissionAndRegister(); });
    EXPECT_EQ(registered.wait_for(100ms), std::future_status::timeout) << "unpair 전에 등록이 끝나면 안 된다";
    releasePromise.set_value();
    remover.join();
    const auto result = registered.get();

    ASSERT_TRUE(result.ok());
    EXPECT_TRUE(result.value->restored);
    EXPECT_EQ(readConfig(), "SN-2,102\nSN-1," + std::to_string(lastNode) + "\n");
    EXPECT_TRUE(controller->sendCommand("SN-1", DeviceCommand::turnOn()));
    EXPECT_EQ(subcommands().back()[2], std::to_string(lastNode));
}

// ---- E9 + R7: DB 저장에 실패하면 Matter 쪽 등록(매핑·파일)까지 정리한다 ----

TEST_F(MatterControllerTest, DatabaseFailureAfterPairingCleansUpMatterRegistration) {
    const std::string dbPath = (dir_ / "test.db").string();
    DatabaseManager database;
    ASSERT_TRUE(database.init(dbPath));
    {
        sqlite3* raw = nullptr;
        ASSERT_EQ(sqlite3_open(dbPath.c_str(), &raw), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(raw, "CREATE TRIGGER reject_device BEFORE INSERT ON devices BEGIN SELECT RAISE(ABORT, 'no'); END;",
                               nullptr, nullptr, nullptr), SQLITE_OK);
        sqlite3_close_v2(raw);
    }
    DriverManager deviceDrivers;
    FakeClock clock;
    DelayedCommandScheduler scheduler{clock};
    DeviceManager manager(database, deviceDrivers, scheduler, clock);
    manager.registerDriver(ProtocolType::MATTER, controller.get());
    runner.respond = [](const std::vector<std::string>& sub) {
        if (startsWith(sub, {"pairing", "code-wifi"})) return FakeChipToolOutput::ok("Device commissioning completed with success");
        if (startsWith(sub, {"basicinformation"})) return FakeChipToolOutput::ok("SerialNumber: SN-NEW");
        return FakeChipToolOutput::ok("");
    };

    EXPECT_FALSE(commissionVia(manager, controller.get(), ProtocolType::MATTER, "plug", kGoodCode, "ssid", "pw"));

    EXPECT_TRUE(manager.getAllDevices().empty());
    EXPECT_EQ(controller->readEnergy("SN-NEW").error.code, ErrorCode::DeviceNotFound);  // 매핑 없음
    EXPECT_EQ(readConfig(), "SN-1,101\nSN-2,102\n");                                     // 파일 줄 없음
    bool unpairRan = false;
    for (const auto& sub : subcommands()) unpairRan = unpairRan || startsWith(sub, {"pairing", "unpair"});
    EXPECT_TRUE(unpairRan);
    database.close();
}

// ---- E9: DB 저장에 실패하면 등록을 되돌리고 커미셔닝 실패 ----

class CommissionRollbackTest : public ::testing::Test {
protected:
    void SetUp() override {
        dir_ = fs::temp_directory_path() /
               (std::string("hac_rollback_test_") + std::to_string(::getpid()) + "_" +
                ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(dir_);
        fs::create_directories(dir_);
        dbPath_ = (dir_ / "test.db").string();
        ASSERT_TRUE(database.init(dbPath_));
        manager.registerDriver(ProtocolType::TCP_DIY, &tcpFake);
    }
    void TearDown() override {
        database.close();
        fs::remove_all(dir_);
    }
    void rejectDeviceInserts() {
        sqlite3* raw = nullptr;
        ASSERT_EQ(sqlite3_open(dbPath_.c_str(), &raw), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(raw, "CREATE TRIGGER reject_device BEFORE INSERT ON devices BEGIN SELECT RAISE(ABORT, 'no'); END;"
                                    "CREATE TRIGGER reject_device_update BEFORE UPDATE ON devices BEGIN SELECT RAISE(ABORT, 'no'); END;",
                               nullptr, nullptr, nullptr), SQLITE_OK);
        sqlite3_close_v2(raw);
    }

    fs::path dir_;
    std::string dbPath_;
    DatabaseManager database;
    DriverManager deviceDrivers;
    FakeClock clock;
    DelayedCommandScheduler scheduler{clock};
    DeviceManager manager{database, deviceDrivers, scheduler, clock};
    FakeProtocolDriver tcpFake;
};

TEST_F(CommissionRollbackTest, DatabaseFailureUndoesRegistrationAndReportsFailure) {
    rejectDeviceInserts();
    tcpFake.commissionResult = Result<CommissionOutcome>::success(CommissionOutcome{"NEW_1"});

    EXPECT_FALSE(commissionVia(manager, &tcpFake, ProtocolType::TCP_DIY, "lamp", ""));

    EXPECT_TRUE(manager.getAllDevices().empty());
    EXPECT_TRUE(database.loadActiveDevices().empty());
}

// DB를 먼저 쓰므로 실패하면 메모리는 처음부터 바뀌지 않는다(이전 기기 그대로)
TEST_F(CommissionRollbackTest, DatabaseFailureOnReRegistrationKeepsPreviousDevice) {
    ASSERT_TRUE(manager.addDevice("A", "old name", ProtocolType::TCP_DIY, {}));
    rejectDeviceInserts();

    EXPECT_FALSE(manager.addDevice("A", "new name", ProtocolType::TCP_DIY, {}));

    Device device;
    ASSERT_TRUE(manager.getDevice("A", device));
    EXPECT_EQ(device.name, "old name");
}

// ---- 자동 확인 연속 실패·재시도·실패 출력 로그 ----

TEST_F(MatterControllerTest, AutomaticReadRequiresTwoConsecutiveFailuresWithCooldown) {
    runner.respond = [](const std::vector<std::string>&) { return FakeChipToolOutput::timeout(); };

    EXPECT_EQ(controller->readDeviceState("SN-1", false), "UNKNOWN");
    ASSERT_EQ(runner.callsSnapshot().size(), 1u);

    clock.advance(MatterController::kFirstFailureRetryInterval - 1s);
    EXPECT_EQ(controller->readDeviceState("SN-1", false), "UNKNOWN");
    EXPECT_EQ(runner.callsSnapshot().size(), 1u);

    clock.advance(1s);
    EXPECT_EQ(controller->readDeviceState("SN-1", false), "OFFLINE");
    EXPECT_EQ(runner.callsSnapshot().size(), 2u);
}

TEST_F(MatterControllerTest, AutomaticReadSuccessResetsFailureStreak) {
    runner.respond = [](const std::vector<std::string>&) { return FakeChipToolOutput::timeout(); };
    EXPECT_EQ(controller->readDeviceState("SN-1", false), "UNKNOWN");
    ASSERT_EQ(runner.callsSnapshot().size(), 1u);

    clock.advance(MatterController::kFirstFailureRetryInterval);
    runner.respond = [](const std::vector<std::string>&) { return FakeChipToolOutput::ok("Data = true"); };
    EXPECT_EQ(controller->readDeviceState("SN-1", false), "ON");
    ASSERT_EQ(runner.callsSnapshot().size(), 2u);

    runner.respond = [](const std::vector<std::string>&) { return FakeChipToolOutput::timeout(); };
    EXPECT_EQ(controller->readDeviceState("SN-1", false), "UNKNOWN");
    EXPECT_EQ(runner.callsSnapshot().size(), 3u);

    clock.advance(MatterController::kFirstFailureRetryInterval);
    EXPECT_EQ(controller->readDeviceState("SN-1", false), "OFFLINE");
    EXPECT_EQ(runner.callsSnapshot().size(), 4u);
}

TEST_F(MatterControllerTest, StateAndEnergyFailuresCombineIntoOfflineStreak) {
    runner.respond = [](const std::vector<std::string>&) { return FakeChipToolOutput::timeout(); };
    EXPECT_EQ(controller->readDeviceState("SN-1", false), "UNKNOWN");
    ASSERT_EQ(runner.callsSnapshot().size(), 1u);

    clock.advance(MatterController::kFirstFailureRetryInterval);
    EXPECT_EQ(controller->readEnergy("SN-1").error.code, ErrorCode::DeviceUnreachable);
    ASSERT_EQ(runner.callsSnapshot().size(), 2u);

    // 전력 실패로 이미 오프라인이 확정돼 다음 자동 상태 조회는 실행하지 않는다
    EXPECT_EQ(controller->readDeviceState("SN-1", false), "OFFLINE");
    EXPECT_EQ(runner.callsSnapshot().size(), 2u);
}

TEST_F(MatterControllerTest, CancelledAndBusyDoNotCountTowardOfflineStreak) {
    DeadlockWatchdog watchdog(10s);
    MatterController quick(runner, fakePinParser, clock, kChipTool, configPath_, storagePath_, 50ms, 1ms);
    ASSERT_TRUE(quick.Initialize());

    // 1회 실패 뒤 취소는 연속 실패로 세지 않는다
    runner.respond = [](const std::vector<std::string>&) { return FakeChipToolOutput::timeout(); };
    EXPECT_EQ(quick.readDeviceState("SN-1", false), "UNKNOWN");
    ASSERT_EQ(runner.callsSnapshot().size(), 1u);

    clock.advance(MatterController::kFirstFailureRetryInterval);
    runner.respond = [](const std::vector<std::string>&) { return ProcessResult{-1, "", false, true, false}; };
    EXPECT_EQ(quick.readDeviceState("SN-1", false), "UNKNOWN");
    ASSERT_EQ(runner.callsSnapshot().size(), 2u);

    // 다른 기기 실행 중 차례를 못 얻은(busy) 자동 조회도 연속 실패로 세지 않는다
    std::promise<void> releaseBlocker;
    std::shared_future<void> blockerReleased = releaseBlocker.get_future().share();
    runner.respond = [blockerReleased](const std::vector<std::string>& sub) {
        if (startsWith(sub, {"onoff", "read", "on-off", "102"})) {
            blockerReleased.wait();
            return FakeChipToolOutput::ok("Data = true");
        }
        return FakeChipToolOutput::timeout();
    };
    auto blocker = std::async(std::launch::async, [&] { return quick.readDeviceState("SN-2", true); });
    while (runner.running.load() == 0) std::this_thread::sleep_for(1ms);

    EXPECT_EQ(quick.readDeviceState("SN-1", false), "UNKNOWN");
    releaseBlocker.set_value();
    EXPECT_EQ(blocker.get(), "ON");

    // 취소·busy 모두 세지 않았으므로 오프라인 확정이 아니고, 성공하면 바로 복구된다
    runner.respond = [](const std::vector<std::string>&) { return FakeChipToolOutput::ok("Data = true"); };
    EXPECT_EQ(quick.readDeviceState("SN-1", false), "ON");
}

TEST_F(MatterControllerTest, ManualRefreshRetriesOnceAndSkipsRetryWhenAlreadyOffline) {
    int attempts = 0;
    runner.respond = [&](const std::vector<std::string>&) {
        return ++attempts == 1 ? FakeChipToolOutput::timeout() : FakeChipToolOutput::ok("Data = true");
    };
    EXPECT_EQ(controller->readDeviceState("SN-1", true), "ON");
    EXPECT_EQ(runner.callsSnapshot().size(), 2u);

    runner.respond = [](const std::vector<std::string>&) { return FakeChipToolOutput::timeout(); };
    EXPECT_EQ(controller->readDeviceState("SN-1", true), "OFFLINE");
    EXPECT_EQ(runner.callsSnapshot().size(), 4u);

    // 이미 오프라인이면 재시도 없이 1번만 묻는다
    EXPECT_EQ(controller->readDeviceState("SN-1", true), "OFFLINE");
    EXPECT_EQ(runner.callsSnapshot().size(), 5u);
}

TEST_F(MatterControllerTest, ControlRetriesOnceAndRespectsOfflineAndCancel) {
    int attempts = 0;
    runner.respond = [&](const std::vector<std::string>&) {
        return ++attempts == 1 ? FakeChipToolOutput::timeout() : FakeChipToolOutput::ok("");
    };
    EXPECT_EQ(controller->trySendCommand("SN-1", DeviceCommand::turnOn()), SendOutcome::Sent);
    EXPECT_EQ(runner.callsSnapshot().size(), 2u);

    runner.respond = [](const std::vector<std::string>&) { return FakeChipToolOutput::timeout(); };
    EXPECT_EQ(controller->trySendCommand("SN-1", DeviceCommand::turnOff()), SendOutcome::Unreachable);
    EXPECT_EQ(runner.callsSnapshot().size(), 4u);

    // 이미 오프라인이면 재시도 없이 1번만 실행한다
    EXPECT_EQ(controller->trySendCommand("SN-1", DeviceCommand::turnOn()), SendOutcome::Unreachable);
    EXPECT_EQ(runner.callsSnapshot().size(), 5u);

    // 취소는 재시도하지 않는다
    runner.respond = [](const std::vector<std::string>&) { return ProcessResult{-1, "", false, true, false}; };
    EXPECT_EQ(controller->trySendCommand("SN-2", DeviceCommand::turnOff()), SendOutcome::Unreachable);
    EXPECT_EQ(runner.callsSnapshot().size(), 6u);
}

// 끄기 첫 시도가 실패한 뒤 재시도 전에 켜기가 끼어들면 옛 끄기는 포기하고 다시 보내지 않는다
TEST_F(MatterControllerTest, NewerOnCommandCancelsRetryOfFailedOffCommand) {
    DeadlockWatchdog watchdog(10s);
    MatterController slowRetry(runner, fakePinParser, clock, kChipTool, configPath_, storagePath_,
                               MatterController::kChipToolWaitLimit, 300ms);
    ASSERT_TRUE(slowRetry.Initialize());

    std::promise<void> firstOffAttemptStarted;
    std::atomic<bool> notified{false};
    runner.respond = [&](const std::vector<std::string>& sub) {
        if (startsWith(sub, {"onoff", "off", "101"})) {
            if (!notified.exchange(true)) firstOffAttemptStarted.set_value();
            return FakeChipToolOutput::timeout();
        }
        return FakeChipToolOutput::ok("");
    };

    auto offResult = std::async(std::launch::async, [&] {
        return slowRetry.trySendCommand("SN-1", DeviceCommand::turnOff());
    });
    firstOffAttemptStarted.get_future().wait();
    // 첫 끄기 호출이 러너에서 빠져나온 뒤(재시도 대기 진입) 다른 스레드에서 켜기를 보낸다
    while (runner.running.load() > 0) std::this_thread::yield();

    EXPECT_EQ(slowRetry.trySendCommand("SN-1", DeviceCommand::turnOn()), SendOutcome::Sent);
    EXPECT_EQ(offResult.get(), SendOutcome::Busy);

    const auto calls = subcommands();
    ASSERT_EQ(calls.size(), 2u);
    EXPECT_TRUE(startsWith(calls[0], {"onoff", "off", "101"}));
    EXPECT_TRUE(startsWith(calls.back(), {"onoff", "on", "101"}));
}

// 이미 오프라인이라 한 번만 보낸 끄기가 실패해도, 그사이 들어온 켜기의 성공을 오프라인으로 덮어쓰지 않는다
TEST_F(MatterControllerTest, LateFailureOfOldCommandDoesNotOverwriteNewerSuccess) {
    DeadlockWatchdog watchdog(10s);
    runner.respond = [](const std::vector<std::string>&) { return FakeChipToolOutput::timeout(); };
    ASSERT_EQ(controller->readDeviceState("SN-1", true), "OFFLINE");

    std::future<SendOutcome> onResult;
    runner.respond = [&](const std::vector<std::string>& sub) {
        if (startsWith(sub, {"onoff", "off"})) {
            onResult = std::async(std::launch::async, [&] { return controller->trySendCommand("SN-1", DeviceCommand::turnOn()); });
            std::this_thread::sleep_for(300ms);  // 켜기가 차례를 기다리기 시작할 시간
            return FakeChipToolOutput::timeout();
        }
        return FakeChipToolOutput::ok("Data = true");
    };
    EXPECT_EQ(controller->trySendCommand("SN-1", DeviceCommand::turnOff()), SendOutcome::Busy);
    EXPECT_EQ(onResult.get(), SendOutcome::Sent);
    EXPECT_EQ(controller->readDeviceState("SN-1", false), "ON");
}

TEST_F(MatterControllerTest, CommandForOtherDeviceDoesNotCancelRetry) {
    DeadlockWatchdog watchdog(10s);
    MatterController slowRetry(runner, fakePinParser, clock, kChipTool, configPath_, storagePath_,
                               MatterController::kChipToolWaitLimit, 300ms);
    ASSERT_TRUE(slowRetry.Initialize());

    std::promise<void> firstOffAttemptStarted;
    std::atomic<int> sn1OffCount{0};
    runner.respond = [&](const std::vector<std::string>& sub) {
        if (startsWith(sub, {"onoff", "off", "101"})) {
            if (++sn1OffCount == 1) {
                firstOffAttemptStarted.set_value();
                return FakeChipToolOutput::timeout();
            }
            return FakeChipToolOutput::ok("");
        }
        return FakeChipToolOutput::ok("");
    };

    auto offResult = std::async(std::launch::async, [&] {
        return slowRetry.trySendCommand("SN-1", DeviceCommand::turnOff());
    });
    firstOffAttemptStarted.get_future().wait();
    while (runner.running.load() > 0) std::this_thread::yield();

    EXPECT_EQ(slowRetry.trySendCommand("SN-2", DeviceCommand::turnOn()), SendOutcome::Sent);
    EXPECT_EQ(offResult.get(), SendOutcome::Sent);
    EXPECT_EQ(sn1OffCount.load(), 2);
    EXPECT_EQ(runner.callsSnapshot().size(), 3u);
}

class MatterHealthCheckFlowTest : public ::testing::Test {
protected:
    void SetUp() override {
        dir_ = fs::temp_directory_path() /
               (std::string("hac_matter_health_test_") + std::to_string(::getpid()) + "_" +
                ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(dir_);
        fs::create_directories(dir_);
        configPath_ = (dir_ / "registered_devices.txt").string();
        std::ofstream(configPath_) << "SN-1,101\n";
        storagePath_ = (dir_ / "chip-tool").string();
        ASSERT_TRUE(database.init(":memory:"));
        controller = std::make_unique<MatterController>(runner, fakePinParser, clock, kChipTool, configPath_, storagePath_,
                                                        MatterController::kChipToolWaitLimit, 1ms);
        ASSERT_TRUE(controller->Initialize());
        manager.registerDriver(ProtocolType::MATTER, controller.get());
        ASSERT_TRUE(manager.addDevice("SN-1", "plug", ProtocolType::MATTER, {}));
    }
    void TearDown() override {
        controller.reset();
        database.close();
        fs::remove_all(dir_);
    }

    fs::path dir_;
    std::string configPath_;
    std::string storagePath_;
    FakeChipToolRunner runner;
    FakeClock clock;
    DatabaseManager database;
    DriverManager deviceDrivers;
    DelayedCommandScheduler scheduler{clock};
    DeviceManager manager{database, deviceDrivers, scheduler, clock};
    std::unique_ptr<MatterController> controller;
};

TEST_F(MatterHealthCheckFlowTest, FirstFailureKeepsOnStateAndSecondFailureAfterMinuteMarksOffline) {
    ASSERT_TRUE(manager.updateDeviceState("SN-1", "ON"));
    runner.respond = [](const std::vector<std::string>&) { return FakeChipToolOutput::timeout(); };

    manager.runHealthCheck();

    Device device;
    ASSERT_TRUE(manager.getDevice("SN-1", device));
    EXPECT_EQ(device.state, "ON");
    EXPECT_FALSE(device.offlineSince.has_value());
    EXPECT_EQ(runner.callsSnapshot().size(), 1u);

    clock.advance(60s);
    manager.runHealthCheck();

    ASSERT_TRUE(manager.getDevice("SN-1", device));
    EXPECT_EQ(device.state, "OFFLINE");
    ASSERT_TRUE(device.offlineSince.has_value());
    EXPECT_EQ(*device.offlineSince, clock.utcNow());
    EXPECT_EQ(runner.callsSnapshot().size(), 2u);
}

TEST_F(MatterControllerTest, FailureOutputForLogKeepsTailStripsAnsiAndControlCharsAndPrefixesLines) {
    std::string raw = "HEAD_MARKER\n";
    for (int i = 0; i < 120; ++i) raw += std::string(40, 'x') + "\n";
    raw += "\033[1;31m[CHIP]\033[0m CASE failed\r\n";
    raw += std::string("detail") + '\x07' + '\x01' + '\x7f' + "end\tvalue\n";
    raw += "TAIL_MARKER\n";

    const std::string formatted = MatterController::failureOutputForLog(raw);

    EXPECT_EQ(formatted.find("HEAD_MARKER"), std::string::npos);
    EXPECT_NE(formatted.find("TAIL_MARKER"), std::string::npos);
    EXPECT_NE(formatted.find("[CHIP] CASE failed"), std::string::npos);
    EXPECT_EQ(formatted.find('\033'), std::string::npos);
    EXPECT_EQ(formatted.find("[1;31m"), std::string::npos);
    EXPECT_EQ(formatted.find("[0m"), std::string::npos);

    const std::string prefix = "[MatterController]   | ";
    std::istringstream lines(formatted);
    std::string line;
    std::size_t lineCount = 0;
    std::size_t contentBytes = 0;
    while (std::getline(lines, line)) {
        ++lineCount;
        ASSERT_GE(line.size(), prefix.size()) << line;
        EXPECT_EQ(line.compare(0, prefix.size(), prefix), 0) << line;
        for (char ch : line) {
            const unsigned char byte = static_cast<unsigned char>(ch);
            EXPECT_GE(byte, 0x20u) << line;
            EXPECT_NE(byte, 0x7fu) << line;
        }
        contentBytes += (line.size() - prefix.size()) + 1;
    }
    EXPECT_GT(lineCount, 0u);
    EXPECT_LE(contentBytes, MatterController::kFailureLogTailBytes);
}

TEST_F(MatterControllerTest, FailureOutputForLogKeepsSingleLongLineAndDropsColorOnlyOutput) {
    const std::string longLine = std::string(MatterController::kFailureLogTailBytes * 2, 'x') + "\n";
    EXPECT_NE(MatterController::failureOutputForLog(longLine).find("xxxx"), std::string::npos);
    EXPECT_TRUE(MatterController::failureOutputForLog("\033[0m\r\n").empty());
    EXPECT_TRUE(MatterController::failureOutputForLog("").empty());
}

TEST_F(MatterControllerTest, RecoveredCommandStillLogsFirstFailureOutput) {
    int attempts = 0;
    runner.respond = [&](const std::vector<std::string>&) {
        return ++attempts == 1 ? ProcessResult{1, "FIRST_ATTEMPT_DETAIL", false, false, false} : FakeChipToolOutput::ok("");
    };
    testing::internal::CaptureStderr();
    const SendOutcome outcome = controller->trySendCommand("SN-1", DeviceCommand::turnOn());
    const std::string log = testing::internal::GetCapturedStderr();
    EXPECT_EQ(outcome, SendOutcome::Sent);
    EXPECT_NE(log.find("FIRST_ATTEMPT_DETAIL"), std::string::npos) << log;
}

TEST_F(MatterControllerTest, ContinuedOfflineLogsFailureOutputOnlyOncePerHour) {
    const std::string detail = "CASE_SESSION_TIMEOUT_DETAIL";
    runner.respond = [&](const std::vector<std::string>&) { return ProcessResult{1, detail, false, false, false}; };

    auto captureAutoRead = [&] {
        testing::internal::CaptureStderr();
        const std::string state = controller->readDeviceState("SN-1", false);
        return std::make_pair(state, testing::internal::GetCapturedStderr());
    };

    const auto first = captureAutoRead();
    EXPECT_EQ(first.first, "UNKNOWN");
    EXPECT_NE(first.second.find(detail), std::string::npos) << first.second;
    ASSERT_EQ(runner.callsSnapshot().size(), 1u);

    clock.advance(MatterController::kFirstFailureRetryInterval);
    const auto second = captureAutoRead();
    EXPECT_EQ(second.first, "OFFLINE");
    EXPECT_NE(second.second.find(detail), std::string::npos) << second.second;
    ASSERT_EQ(runner.callsSnapshot().size(), 2u);

    // 1시간이 지나기 전의 오프라인 재확인은 실행되지만 출력을 다시 남기지 않는다
    clock.advance(MatterController::kFailureOutputLogInterval - MatterController::kOfflineRetryInterval);
    const auto withinHour = captureAutoRead();
    EXPECT_EQ(withinHour.first, "OFFLINE");
    EXPECT_EQ(withinHour.second.find(detail), std::string::npos) << withinHour.second;
    ASSERT_EQ(runner.callsSnapshot().size(), 3u);

    clock.advance(MatterController::kOfflineRetryInterval);
    const auto afterHour = captureAutoRead();
    EXPECT_EQ(afterHour.first, "OFFLINE");
    EXPECT_NE(afterHour.second.find(detail), std::string::npos) << afterHour.second;
    ASSERT_EQ(runner.callsSnapshot().size(), 4u);

    clock.advance(MatterController::kOfflineRetryInterval);
    const auto afterSecondLog = captureAutoRead();
    EXPECT_EQ(afterSecondLog.first, "OFFLINE");
    EXPECT_EQ(afterSecondLog.second.find(detail), std::string::npos) << afterSecondLog.second;
    EXPECT_EQ(runner.callsSnapshot().size(), 5u);
}

}  // namespace
