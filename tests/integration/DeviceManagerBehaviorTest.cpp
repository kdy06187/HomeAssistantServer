#include <gtest/gtest.h>
#include <atomic>
#include <chrono>
#include <future>
#include <thread>
#include "support/LogCapture.hpp"
#include "DeviceManager.hpp"
#include "support/CommissionTestHelper.hpp"
#include "DatabaseManager.hpp"
#include "support/HistoryTestHelper.hpp"
#include "DriverManager.hpp"
#include "PCDriver.hpp"
#include "fakes/FakeClock.hpp"
#include "fakes/FakeProtocolDriver.hpp"
#include "TcpProtocol.hpp"
#include "MatterController.hpp"

namespace {

// 기존 동작 보존 경로(헬스체크 분기, 미등록 ID, 드라이버 부착 조건)를 가짜 드라이버로 확인한다.
class DeviceManagerBehaviorTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(database.init(":memory:"));
        matterFake.reportedCapabilities = MatterController::kCapabilities;
        manager.registerDriver(ProtocolType::MATTER, &matterFake);
        tcpFake.reportedCapabilities = TcpProtocol::kDriverCapabilities;
        manager.registerDriver(ProtocolType::TCP_DIY, &tcpFake);
    }
    std::string dbState(const std::string& id) {
        for (const auto& device : database.loadActiveDevices()) {
            if (device.id == id) return device.state;
        }
        return "(none)";
    }
    DatabaseManager database;
    DriverManager deviceDrivers;
    FakeClock clock;
    DelayedCommandScheduler scheduler{clock};
    DeviceManager manager{database, deviceDrivers, scheduler, clock};
    FakeProtocolDriver matterFake;
    FakeProtocolDriver tcpFake;
};

TEST_F(DeviceManagerBehaviorTest, CommissioningWithoutRegisteredDriverReturnsFalse) {
    DatabaseManager db2;
    ASSERT_TRUE(db2.init(":memory:"));
    DriverManager drivers2;
    DelayedCommandScheduler bareScheduler{clock};
    DeviceManager bare(db2, drivers2, bareScheduler, clock);

    EXPECT_FALSE(commissionVia(bare, nullptr, ProtocolType::MATTER, "plug", ""));
}

TEST_F(DeviceManagerBehaviorTest, MatterRecoveryKeepsDriverReportedIdAndName) {
    matterFake.commissionResult = Result<CommissionOutcome>::success(CommissionOutcome{"1700000000"});

    ASSERT_TRUE(commissionVia(manager, &matterFake, ProtocolType::MATTER, "plug", "pin"));

    Device device;
    ASSERT_TRUE(manager.getDevice("1700000000", device));
    EXPECT_EQ(device.name, "plug");
    EXPECT_EQ(device.protocol_type, ProtocolType::MATTER);
}

TEST_F(DeviceManagerBehaviorTest, FailedCommissioningDoesNotLeakDriverTypesToLaterSameNamedDevice) {
    deviceDrivers.registerDriver(DriverType::PC_DRIVER, [this]() { return std::make_shared<PCDriver>(&tcpFake); });
    tcpFake.commissionResult = Result<CommissionOutcome>::failure(ErrorCode::CommissionFailed, "fail");
    commissionVia(manager, &tcpFake, ProtocolType::TCP_DIY, "desk", "", "", "", {DriverType::PC_DRIVER});
    tcpFake.commissionResult = Result<CommissionOutcome>::success(CommissionOutcome{"FAKE_1"});

    commissionVia(manager, &tcpFake, ProtocolType::TCP_DIY, "desk", "");

    Device device;
    ASSERT_TRUE(manager.getDevice("FAKE_1", device));
    EXPECT_TRUE(device.driver_types.empty());
}

// 커미셔닝 도중 취소(서버 종료)되면 드라이버가 취소 플래그를 보고 끝내고, 아무것도 등록되지 않는다
TEST_F(DeviceManagerBehaviorTest, ShutdownDuringCommissioningCancelsWithoutRegistering) {
    tcpFake.commissionResult = Result<CommissionOutcome>::success(CommissionOutcome{"FAKE_1"});
    std::atomic<bool> cancel{false};
    tcpFake.onCommission = [&] { cancel = true; };

    EXPECT_FALSE(commissionVia(manager, &tcpFake, ProtocolType::TCP_DIY, "lamp", "", "", "", {}, &cancel));

    EXPECT_TRUE(manager.getAllDevices().empty());
    EXPECT_TRUE(database.loadActiveDevices().empty());
}

// P2: 드라이버가 성공을 돌려준 직후 종료가 시작되면 등록하지 않고 드라이버 쪽 등록을 정리한다
TEST_F(DeviceManagerBehaviorTest, ShutdownRightAfterDriverSuccessDoesNotRegister) {
    tcpFake.commissionResult = Result<CommissionOutcome>::success(CommissionOutcome{"FAKE_1"});
    tcpFake.ignoreCancel = true;
    tcpFake.onCommission = [this] { manager.beginShutdown(); };

    EXPECT_FALSE(commissionVia(manager, &tcpFake, ProtocolType::TCP_DIY, "lamp", ""));

    EXPECT_TRUE(manager.getAllDevices().empty());
    EXPECT_TRUE(database.loadActiveDevices().empty());
    // 드라이버에는 "등록 안 함"을 알려 그쪽이 만든 것만 정리하게 한다(TCP는 RESET)
    EXPECT_EQ(tcpFake.finalizedOutcomes, (std::vector<std::pair<std::string, bool>>{{"FAKE_1", false}}));
}

// P8: 취소된 뒤에는 드라이버를 부르지 않는다
TEST_F(DeviceManagerBehaviorTest, CommissioningAfterShutdownDoesNotCallDriver) {
    const std::atomic<bool> cancel{true};
    EXPECT_FALSE(commissionVia(manager, &matterFake, ProtocolType::MATTER, "plug", "pin", "", "", {}, &cancel));
    EXPECT_TRUE(matterFake.commissionRequests.empty());
}

// P6: 커미셔닝과 종료 시작이 동시에 일어나도 경합 없이 끝난다(TSan)
TEST_F(DeviceManagerBehaviorTest, ConcurrentShutdownAndCommissioningIsRaceFree) {
    tcpFake.commissionResult = Result<CommissionOutcome>::success(CommissionOutcome{"FAKE_1"});
    std::thread commissioner([this] {
        for (int i = 0; i < 50; ++i) commissionVia(manager, &tcpFake, ProtocolType::TCP_DIY, "lamp", "");
    });
    std::thread stopper([this] {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        manager.beginShutdown();
    });
    commissioner.join();
    stopper.join();
    EXPECT_FALSE(commissionVia(manager, &tcpFake, ProtocolType::TCP_DIY, "lamp", ""));  // 종료 뒤 등록은 Cancelled
}

TEST_F(DeviceManagerBehaviorTest, EnergyForUnregisteredIdFailsWithoutReadingDriver) {
    const auto energy = manager.readEnergy("NOPE");

    ASSERT_FALSE(energy.ok());
    EXPECT_EQ(energy.error.code, ErrorCode::DeviceNotFound);
    EXPECT_TRUE(matterFake.energyReadIds.empty());
}

// TCP 기기는 프로토콜을 보고 곧바로 거부한다. 어느 드라이버에도 묻지 않는다
TEST_F(DeviceManagerBehaviorTest, EnergyForTcpDeviceIsUnsupportedWithoutAskingAnyDriver) {
    tcpFake.commissionResult = Result<CommissionOutcome>::success(CommissionOutcome{"ARD_1"});
    commissionVia(manager, &tcpFake, ProtocolType::TCP_DIY, "lamp", "");
    tcpFake.energyResult = Result<EnergyReading>::failure(ErrorCode::UnsupportedOperation, "unsupported");
    matterFake.energyResult = Result<EnergyReading>::success(EnergyReading{42, 7});

    const auto energy = manager.readEnergy("ARD_1");

    ASSERT_FALSE(energy.ok());
    EXPECT_EQ(energy.error.code, ErrorCode::UnsupportedOperation);
    EXPECT_TRUE(matterFake.energyReadIds.empty());
    EXPECT_TRUE(tcpFake.energyReadIds.empty());
}

TEST_F(DeviceManagerBehaviorTest, EnergyWithoutProtocolDriverIsUnsupported) {
    DatabaseManager db2;
    ASSERT_TRUE(db2.init(":memory:"));
    DriverManager drivers2;
    DelayedCommandScheduler bareScheduler{clock};
    DeviceManager bare(db2, drivers2, bareScheduler, clock);
    bare.addDevice("PLUG", "plug", ProtocolType::MATTER, {});

    const auto energy = bare.readEnergy("PLUG");

    ASSERT_FALSE(energy.ok());
    EXPECT_EQ(energy.error.code, ErrorCode::UnsupportedOperation);  // 드라이버가 없으면 기능 없음으로 본다
}

TEST_F(DeviceManagerBehaviorTest, HealthCheckRecordsEnergyOnlyForOnlineMatterDevices) {
    matterFake.commissionResult = Result<CommissionOutcome>::success(CommissionOutcome{"M_1"});
    commissionVia(manager, &matterFake, ProtocolType::MATTER, "plug", "");
    tcpFake.commissionResult = Result<CommissionOutcome>::success(CommissionOutcome{"T_1"});
    commissionVia(manager, &tcpFake, ProtocolType::TCP_DIY, "lamp", "");
    matterFake.energyResult = Result<EnergyReading>::success(EnergyReading{5, 300});

    manager.runHealthCheck(); // 둘 다 ON
    EXPECT_EQ(latestLogs(database, "M_1").value->size(), 1u);
    EXPECT_TRUE(latestLogs(database, "T_1").value->empty());

    matterFake.stateToReturn = "OFFLINE";
    manager.runHealthCheck();
    EXPECT_EQ(latestLogs(database, "M_1").value->size(), 1u); // OFFLINE이면 기록 없음
    matterFake.stateToReturn = "UNKNOWN";
    manager.runHealthCheck();
    EXPECT_EQ(latestLogs(database, "M_1").value->size(), 1u);
}

// 예전에는 UNKNOWN이면 DB를 OFF(0)로 덮었다. 이제 "모름"은 저장된 상태를 바꾸지 않는다
TEST_F(DeviceManagerBehaviorTest, HealthCheckUnknownStateKeepsDatabaseState) {
    commissionVia(manager, &tcpFake, ProtocolType::TCP_DIY, "lamp", "");
    manager.executeCommand("FAKE_1", DeviceCommand::turnOn());
    ASSERT_EQ(dbState("FAKE_1"), "ON");
    tcpFake.stateToReturn = "UNKNOWN";

    manager.runHealthCheck();

    EXPECT_EQ(dbState("FAKE_1"), "ON");
}

TEST_F(DeviceManagerBehaviorTest, HealthCheckExceptionOnOneDeviceDoesNotSkipTheOthers) {
    matterFake.commissionResult = Result<CommissionOutcome>::success(CommissionOutcome{"M_1"});
    commissionVia(manager, &matterFake, ProtocolType::MATTER, "plug", "");
    tcpFake.commissionResult = Result<CommissionOutcome>::success(CommissionOutcome{"T_1"});
    commissionVia(manager, &tcpFake, ProtocolType::TCP_DIY, "lamp", "");
    manager.executeCommand("T_1", DeviceCommand::turnOn());
    matterFake.throwOnReadState = true;
    tcpFake.stateToReturn = "OFFLINE";

    EXPECT_NO_THROW(manager.runHealthCheck());

    EXPECT_EQ(dbState("T_1"), "OFF"); // 순회 순서와 무관하게 정상 기기도 점검됨
}

// 상태가 그대로면 매분 점검이 아무 줄도 남기지 않고, 바뀐 순간과 1시간 요약만 남긴다
TEST_F(DeviceManagerBehaviorTest, HealthCheckLogsOnlyChangesAndHourlySummary) {
    commissionVia(manager, &tcpFake, ProtocolType::TCP_DIY, "lamp", "");
    tcpFake.stateToReturn = "ON";
    manager.runHealthCheck();  // 첫 점검: 상태 반영 + 요약

    const auto logsDuring = [&](auto action) {
        LogCapture capture;
        capture.start();
        action();
        capture.stop();
        return capture.text();
    };
    EXPECT_EQ(logsDuring([&] { manager.runHealthCheck(); }), "");

    tcpFake.stateToReturn = "OFFLINE";
    const std::string changed = logsDuring([&] { manager.runHealthCheck(); });
    EXPECT_NE(changed.find("FAKE_1 -> OFFLINE"), std::string::npos);
    EXPECT_EQ(changed.find("상태 요약"), std::string::npos);
    EXPECT_EQ(logsDuring([&] { manager.runHealthCheck(); }), "");

    clock.advance(std::chrono::hours(1));
    EXPECT_NE(logsDuring([&] { manager.runHealthCheck(); }).find("온라인 0, 오프라인 1, 모름 0 (오프라인: FAKE_1)"), std::string::npos);
}

TEST_F(DeviceManagerBehaviorTest, HealthCheckWithNoDevicesDoesNothing) {
    EXPECT_NO_THROW(manager.runHealthCheck());
}

TEST_F(DeviceManagerBehaviorTest, ActiveDeviceIdsReflectsRegistrationAndRemoval) {
    commissionVia(manager, &tcpFake, ProtocolType::TCP_DIY, "lamp", "");
    EXPECT_EQ(manager.activeDeviceIds().count("FAKE_1"), 1u);

    manager.removeDevice("FAKE_1");

    EXPECT_TRUE(manager.activeDeviceIds().empty());
}

TEST_F(DeviceManagerBehaviorTest, RemoveUnknownDeviceReturnsFalse) {
    EXPECT_FALSE(manager.removeDevice("NOPE").ok());
}

// 오프라인 기기는 해제가 실패하지만 DB·메모리에서 숨겼으면 삭제 성공이다(unpaired=false)
TEST_F(DeviceManagerBehaviorTest, RemoveSucceedsWhenUnpairFails) {
    manager.addDevice("ARD_1", "lamp", ProtocolType::TCP_DIY, {});
    tcpFake.unpairResult = false;

    const auto outcome = manager.removeDevice("ARD_1");

    ASSERT_TRUE(outcome.ok());
    EXPECT_FALSE(outcome.value->unpaired);

    Device device;
    EXPECT_FALSE(manager.getDevice("ARD_1", device));
    EXPECT_EQ(dbState("ARD_1"), "(none)");
    ASSERT_EQ(tcpFake.unpairedIds.size(), 1u);
}

// OFFLINE은 getDeviceState 경로에서 한 번 저장된다(재시작 뒤 OFF로 보임)
TEST_F(DeviceManagerBehaviorTest, HealthCheckOfflineStoresInactiveOnce) {
    manager.addDevice("ARD_1", "lamp", ProtocolType::TCP_DIY, {});
    ASSERT_TRUE(manager.updateDeviceState("ARD_1", "ON"));
    tcpFake.stateToReturn = "OFFLINE";

    manager.runHealthCheck();

    EXPECT_EQ(dbState("ARD_1"), "OFF");
    Device device;
    ASSERT_TRUE(manager.getDevice("ARD_1", device));
    EXPECT_EQ(device.state, "OFFLINE");
}

// 이력 조회의 DB 오류 코드(limit<=0 → InvalidRequest)를 Internal로 바꾸지 않는다
TEST_F(DeviceManagerBehaviorTest, EnergyHistoryKeepsDbErrorCode) {
    manager.addDevice("PLUG", "plug", ProtocolType::MATTER, {});

    HistoryQuery query;
    query.limit = 0;
    const auto history = manager.getEnergyHistory("PLUG", query);

    ASSERT_FALSE(history.ok());
    EXPECT_EQ(history.error.code, ErrorCode::InvalidRequest);
}

} // namespace

// 14b-6 R1: 드라이버가 차례를 얻지 못하면(Busy) 502로 답하되 온라인 기기를 OFFLINE으로 바꾸지 않는다
TEST_F(DeviceManagerBehaviorTest, BusyDriverFailsCommandWithoutMarkingDeviceOffline) {
    ASSERT_TRUE(manager.addDevice("SN-1", "plug", ProtocolType::MATTER, {}));
    ASSERT_TRUE(manager.updateDeviceState("SN-1", "ON"));
    matterFake.busyOnSend = true;

    const CommandResult result = manager.executeCommand("SN-1", DeviceCommand::turnOff());
    EXPECT_EQ(result.outcome, CommandOutcome::Failed);
    EXPECT_EQ(result.error.code, ErrorCode::DeviceUnreachable);
    EXPECT_EQ(result.state, "ON");
    Device stored;
    ASSERT_TRUE(manager.getDevice("SN-1", stored));
    EXPECT_EQ(stored.state, "ON");

    // 기기가 정말 응답하지 않으면 지금처럼 OFFLINE
    matterFake.busyOnSend = false;
    matterFake.sendCommandResult = false;
    EXPECT_EQ(manager.executeCommand("SN-1", DeviceCommand::turnOff()).state, "OFFLINE");
}

// 14b-6 R2: 같은 기기 전력 조회가 오래 걸리면 뒤 조회는 상한만 기다리고 502(쌓여서 HTTP 작업 스레드를 묶지 않음)
TEST(DeviceManagerEnergyWaitTest, SecondEnergyReadForSameDeviceGivesUpAfterWaitLimit) {
    DatabaseManager database;
    ASSERT_TRUE(database.init(":memory:"));
    DriverManager deviceDrivers;
    FakeClock clock;
    DelayedCommandScheduler scheduler{clock};
    DeviceManager manager{database, deviceDrivers, scheduler, clock, std::chrono::milliseconds(100)};
    FakeProtocolDriver matterFake;
    matterFake.reportedCapabilities = MatterController::kCapabilities;
    manager.registerDriver(ProtocolType::MATTER, &matterFake);
    ASSERT_TRUE(manager.addDevice("SN-1", "plug", ProtocolType::MATTER, {}));

    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
    std::atomic<int> reads{0};
    matterFake.onReadEnergy = [&, released](const std::string&) {
        if (++reads == 1) released.wait();
        return Result<EnergyReading>::success(EnergyReading{10, 20});
    };
    auto slow = std::async(std::launch::async, [&] { return manager.readEnergy("SN-1"); });
    while (reads.load() == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));

    const auto started = std::chrono::steady_clock::now();
    const auto second = manager.readEnergy("SN-1");
    const auto waited = std::chrono::steady_clock::now() - started;
    ASSERT_FALSE(second.ok());
    EXPECT_EQ(second.error.code, ErrorCode::DeviceUnreachable);
    EXPECT_GE(waited, std::chrono::milliseconds(90));
    EXPECT_LT(waited, std::chrono::seconds(2));
    EXPECT_EQ(reads.load(), 1);  // 두 번째는 드라이버까지 가지 않았다

    release.set_value();
    EXPECT_TRUE(slow.get().ok());
}

