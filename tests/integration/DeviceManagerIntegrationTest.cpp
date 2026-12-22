#include <gtest/gtest.h>
#include "DeviceManager.hpp"
#include "support/CommissionTestHelper.hpp"
#include "DatabaseManager.hpp"
#include "support/HistoryTestHelper.hpp"
#include "DriverManager.hpp"
#include "PCDriver.hpp"
#include "PeriodicTasks.hpp"
#include "fakes/FakeClock.hpp"
#include "fakes/FakeProtocolDriver.hpp"
#include "TcpProtocol.hpp"
#include "MatterController.hpp"
#include <atomic>
#include <chrono>
#include <thread>

namespace {

// DB는 메모리, 프로토콜 드라이버는 가짜로 DeviceManager를 조립한다.
class DeviceManagerIntegrationTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(database.init(":memory:"));
        matterFake.reportedCapabilities = MatterController::kCapabilities;
        manager.registerDriver(ProtocolType::MATTER, &matterFake);
        tcpFake.reportedCapabilities = TcpProtocol::kDriverCapabilities;
        manager.registerDriver(ProtocolType::TCP_DIY, &tcpFake);
    }

    Device findInDatabase(const std::string& id) {
        for (const auto& device : database.loadActiveDevices()) {
            if (device.id == id) return device;
        }
        return Device();
    }

    DatabaseManager database;
    DriverManager deviceDrivers;
    FakeClock clock;
    DelayedCommandScheduler scheduler{clock};
    DeviceManager manager{database, deviceDrivers, scheduler, clock};
    FakeProtocolDriver matterFake;
    FakeProtocolDriver tcpFake;
};

TEST_F(DeviceManagerIntegrationTest, CommissioningSuccessRegistersDeviceWithDriverTypes) {
    deviceDrivers.registerDriver(DriverType::PC_DRIVER, [this]() {
        return std::make_shared<PCDriver>(&tcpFake);
    });

    const bool result = commissionVia(manager, &tcpFake, ProtocolType::TCP_DIY, "desk", "10.0.0.1", "ssid", "pw",
                                                   {DriverType::PC_DRIVER});

    EXPECT_TRUE(result);
    ASSERT_EQ(tcpFake.commissionRequests.size(), 1u);
    EXPECT_EQ(tcpFake.commissionRequests[0].name, "desk");
    EXPECT_EQ(tcpFake.commissionRequests[0].ssid, "ssid");
    Device inMemory;
    ASSERT_TRUE(manager.getDevice("FAKE_1", inMemory));
    EXPECT_EQ(inMemory.attached_drivers.size(), 1u);
    const Device saved = findInDatabase("FAKE_1");
    EXPECT_EQ(saved.name, "desk");
    EXPECT_EQ(saved.protocol_type, ProtocolType::TCP_DIY);
    ASSERT_EQ(saved.driver_types.size(), 1u);
    EXPECT_EQ(saved.driver_types[0], DriverType::PC_DRIVER);
}

TEST_F(DeviceManagerIntegrationTest, CommissioningPassesActiveIdsSnapshotToDriver) {
    commissionVia(manager, &tcpFake, ProtocolType::TCP_DIY, "first", "");
    tcpFake.commissionResult = Result<CommissionOutcome>::success(CommissionOutcome{"FAKE_2"});

    commissionVia(manager, &tcpFake, ProtocolType::TCP_DIY, "second", "");

    ASSERT_EQ(tcpFake.commissionActiveIds.size(), 2u);
    EXPECT_TRUE(tcpFake.commissionActiveIds[0].empty());
    EXPECT_EQ(tcpFake.commissionActiveIds[1].count("FAKE_1"), 1u);
}

TEST_F(DeviceManagerIntegrationTest, CommissioningFailureRegistersNothing) {
    tcpFake.commissionResult = Result<CommissionOutcome>::failure(ErrorCode::CommissionFailed, "fail");

    EXPECT_FALSE(commissionVia(manager, &tcpFake, ProtocolType::TCP_DIY, "desk", ""));

    EXPECT_TRUE(manager.getAllDevices().empty());
    EXPECT_TRUE(database.loadActiveDevices().empty());
}

// 빈 ID는 등록할 수 없으므로 실패이고, 드라이버에 정리를 알린다
TEST_F(DeviceManagerIntegrationTest, CommissioningWithEmptyDeviceIdRegistersNothingAndFails) {
    matterFake.commissionResult = Result<CommissionOutcome>::success(CommissionOutcome{});

    EXPECT_FALSE(commissionVia(manager, &matterFake, ProtocolType::MATTER, "plug", ""));
    EXPECT_EQ(matterFake.finalizedOutcomes, (std::vector<std::pair<std::string, bool>>{{"", false}}));

    EXPECT_TRUE(manager.getAllDevices().empty());
}

TEST_F(DeviceManagerIntegrationTest, ControlSuccessSetsStateOn) {
    commissionVia(manager, &tcpFake, ProtocolType::TCP_DIY, "lamp", "");

    EXPECT_EQ(manager.executeCommand("FAKE_1", DeviceCommand::turnOn()).outcome, CommandOutcome::Succeeded);

    ASSERT_EQ(tcpFake.sentCommands.size(), 1u);
    EXPECT_EQ(tcpFake.sentCommands[0].second, DeviceCommand::turnOn());
    Device device;
    ASSERT_TRUE(manager.getDevice("FAKE_1", device));
    EXPECT_EQ(device.state, "ON");
    EXPECT_EQ(findInDatabase("FAKE_1").state, "ON");
}

TEST_F(DeviceManagerIntegrationTest, ControlFailureReturnsUnreachableAndMarksOffline) {
    commissionVia(manager, &tcpFake, ProtocolType::TCP_DIY, "lamp", "");
    tcpFake.sendCommandResult = false;

    const CommandResult result = manager.executeCommand("FAKE_1", DeviceCommand::turnOn());

    EXPECT_EQ(result.outcome, CommandOutcome::Failed);
    EXPECT_EQ(result.error.code, ErrorCode::DeviceUnreachable);

    Device device;
    ASSERT_TRUE(manager.getDevice("FAKE_1", device));
    EXPECT_EQ(device.state, "OFFLINE");
}

TEST_F(DeviceManagerIntegrationTest, ControlUnknownDeviceReturnsDeviceNotFound) {
    const CommandResult result = manager.executeCommand("NOPE", DeviceCommand::turnOn());

    EXPECT_EQ(result.outcome, CommandOutcome::Failed);
    EXPECT_EQ(result.error.code, ErrorCode::DeviceNotFound);
}

TEST(DeviceManagerPcDriverTest, OffOnRunningPcSendsShutdownMessageAndDefersHardware) {
    DatabaseManager database;
    DriverManager deviceDrivers;
    FakeClock clock;
    DelayedCommandScheduler scheduler{clock};
    DeviceManager manager{database, deviceDrivers, scheduler, clock};
    FakeProtocolDriver tcpFake;
    ASSERT_TRUE(database.init(":memory:"));
    tcpFake.reportedCapabilities = TcpProtocol::kDriverCapabilities;
    manager.registerDriver(ProtocolType::TCP_DIY, &tcpFake);
    deviceDrivers.registerDriver(DriverType::PC_DRIVER, [&tcpFake]() {
        return std::make_shared<PCDriver>(&tcpFake);
    });
    commissionVia(manager, &tcpFake, ProtocolType::TCP_DIY, "pc", "", "", "", {DriverType::PC_DRIVER});
    manager.updateDeviceState("FAKE_1", "ON");

    const CommandResult result = manager.executeCommand("FAKE_1", DeviceCommand::turnOff());

    EXPECT_EQ(result.outcome, CommandOutcome::Accepted);
    EXPECT_EQ(result.delaySeconds, 45);

    ASSERT_EQ(tcpFake.pcAgentMessages.size(), 1u);
    EXPECT_NE(tcpFake.pcAgentMessages[0].find("SHUTDOWN"), std::string::npos);
    EXPECT_TRUE(tcpFake.sentMessages.empty());
    EXPECT_TRUE(tcpFake.sentCommands.empty());
}

// 종료 신호가 닿지 않으면 예약도 하드웨어 실행도 없다. 강제하면 예약되고, 그 사이 켜기로 취소할 수 있다
TEST(DeviceManagerPcDriverTest, OffWithoutPcAgentIsRefusedUnlessForced) {
    DatabaseManager database;
    DriverManager deviceDrivers;
    FakeClock clock;
    DelayedCommandScheduler scheduler{clock};
    DeviceManager manager{database, deviceDrivers, scheduler, clock};
    FakeProtocolDriver tcpFake;
    ASSERT_TRUE(database.init(":memory:"));
    tcpFake.pcAgentResult = Status::failure(ErrorCode::DeviceUnreachable, "no agent");
    manager.registerDriver(ProtocolType::TCP_DIY, &tcpFake);
    deviceDrivers.registerDriver(DriverType::PC_DRIVER, [&tcpFake]() {
        return std::make_shared<PCDriver>(&tcpFake);
    });
    ASSERT_TRUE(manager.addDevice("PC", "pc", ProtocolType::TCP_DIY, {DriverType::PC_DRIVER}));
    manager.updateDeviceState("PC", "ON");

    const CommandResult refused = manager.executeCommand("PC", DeviceCommand::turnOff());
    EXPECT_EQ(refused.outcome, CommandOutcome::Failed);
    EXPECT_EQ(refused.error.code, ErrorCode::PcAgentUnavailable);
    EXPECT_EQ(refused.state, "ON");
    EXPECT_FALSE(scheduler.pending("PC"));

    const CommandResult forced = manager.executeCommand("PC", DeviceCommand::turnOff(), true);
    EXPECT_EQ(forced.outcome, CommandOutcome::Accepted);
    EXPECT_EQ(forced.delaySeconds, 45);
    EXPECT_TRUE(scheduler.pending("PC"));
    EXPECT_TRUE(tcpFake.sentCommands.empty());

    EXPECT_EQ(manager.executeCommand("PC", DeviceCommand::turnOn()).outcome, CommandOutcome::Succeeded);
    EXPECT_FALSE(scheduler.pending("PC"));
}

// 처음 끊긴 시각을 유지하고, 돌아오면 지우고, 다시 끊기면 새로 센다
TEST_F(DeviceManagerIntegrationTest, OfflineSinceKeepsFirstTimeAndResetsOnRecovery) {
    ASSERT_TRUE(manager.addDevice("A", "lamp", ProtocolType::TCP_DIY, {}));
    const auto offlineSince = [&] {
        Device device;
        EXPECT_TRUE(manager.getDevice("A", device));
        return device.offlineSince;
    };
    EXPECT_FALSE(offlineSince());

    const auto firstOffline = clock.utcNow();
    tcpFake.stateToReturn = "OFFLINE";
    manager.getDeviceState("A");
    clock.advance(std::chrono::minutes(10));
    manager.getDeviceState("A");
    EXPECT_EQ(offlineSince(), firstOffline);

    // 상태를 모르는 것은 복귀가 아니다
    tcpFake.stateToReturn = "UNKNOWN";
    manager.getDeviceState("A");
    EXPECT_EQ(offlineSince(), firstOffline);

    tcpFake.stateToReturn = "ON";
    manager.getDeviceState("A");
    EXPECT_FALSE(offlineSince());

    tcpFake.sendCommandResult = false;
    manager.executeCommand("A", DeviceCommand::turnOff());
    EXPECT_EQ(offlineSince(), clock.utcNow());
}

TEST_F(DeviceManagerIntegrationTest, GetDeviceStateReadsDriverAndUpdatesState) {
    commissionVia(manager, &tcpFake, ProtocolType::TCP_DIY, "lamp", "");
    tcpFake.stateToReturn = "OFF";

    EXPECT_EQ(manager.getDeviceState("FAKE_1"), "OFF");
    EXPECT_EQ(manager.getDeviceState("NOPE"), "UNKNOWN");
}

TEST_F(DeviceManagerIntegrationTest, RemoveDeviceUnpairsAndDeletesFromListAndDatabase) {
    commissionVia(manager, &tcpFake, ProtocolType::TCP_DIY, "lamp", "");

    EXPECT_TRUE(manager.removeDevice("FAKE_1").ok());

    ASSERT_EQ(tcpFake.unpairedIds.size(), 1u);
    EXPECT_EQ(tcpFake.unpairedIds[0], "FAKE_1");
    EXPECT_TRUE(manager.getAllDevices().empty());
    EXPECT_TRUE(database.loadActiveDevices().empty());
}

TEST_F(DeviceManagerIntegrationTest, HealthCheckMarksOfflineDeviceInDatabase) {
    commissionVia(manager, &tcpFake, ProtocolType::TCP_DIY, "lamp", "");
    manager.executeCommand("FAKE_1", DeviceCommand::turnOn());
    ASSERT_EQ(findInDatabase("FAKE_1").state, "ON");
    tcpFake.stateToReturn = "OFFLINE";

    manager.runHealthCheck();

    EXPECT_EQ(findInDatabase("FAKE_1").state, "OFF"); // is_active 0
}

TEST_F(DeviceManagerIntegrationTest, HealthCheckSurvivesDriverExceptionsAndKeepsWorking) {
    commissionVia(manager, &matterFake, ProtocolType::MATTER, "plug", "");
    matterFake.throwOnReadEnergy = true;

    EXPECT_NO_THROW(manager.runHealthCheck());

    matterFake.throwOnReadEnergy = false;
    matterFake.throwOnReadState = true;
    EXPECT_NO_THROW(manager.runHealthCheck());

    matterFake.throwOnReadState = false;
    matterFake.energyResult = Result<EnergyReading>::failure(ErrorCode::Internal, "bad");
    EXPECT_NO_THROW(manager.runHealthCheck());

    matterFake.energyResult = Result<EnergyReading>::success(EnergyReading{5, 300});
    EXPECT_NO_THROW(manager.runHealthCheck());
    EXPECT_EQ(latestLogs(database, "FAKE_1").value->size(), 1u);
}

TEST_F(DeviceManagerIntegrationTest, EnergySuccessAccumulatesInDatabase) {
    commissionVia(manager, &matterFake, ProtocolType::MATTER, "plug", "");

    matterFake.energyResult = Result<EnergyReading>::success(EnergyReading{1500, 100});
    auto first = manager.readEnergy("FAKE_1");
    ASSERT_TRUE(first.ok());
    EXPECT_EQ(first.value->activePower_mW, 1500);
    EXPECT_EQ(first.value->totalEnergy_mWh, 100);

    matterFake.energyResult = Result<EnergyReading>::success(EnergyReading{1600, 150});
    auto second = manager.readEnergy("FAKE_1");
    ASSERT_TRUE(second.ok());
    EXPECT_EQ(second.value->totalEnergy_mWh, 150);
}

TEST_F(DeviceManagerIntegrationTest, EnergyFailureReturnsFalseAndKeepsStats) {
    commissionVia(manager, &matterFake, ProtocolType::MATTER, "plug", "");
    matterFake.energyResult = Result<EnergyReading>::failure(ErrorCode::Internal, "bad");

    EXPECT_FALSE(manager.readEnergy("FAKE_1").ok());

    // 통계가 갱신되지 않았다면 첫 기록으로 취급되어 값이 그대로 합계가 된다
    matterFake.energyResult = Result<EnergyReading>::success(EnergyReading{0, 70});
    auto energy = manager.readEnergy("FAKE_1");
    ASSERT_TRUE(energy.ok());
    EXPECT_EQ(energy.value->totalEnergy_mWh, 70);
}

TEST_F(DeviceManagerIntegrationTest, InitFromDatabaseLoadsDevicesAndAttachesDrivers) {
    deviceDrivers.registerDriver(DriverType::PC_DRIVER, [this]() {
        return std::make_shared<PCDriver>(&tcpFake);
    });
    Device stored("PRE_1", "stored", ProtocolType::TCP_DIY);
    stored.driver_types = {DriverType::PC_DRIVER};
    ASSERT_TRUE(database.insertDevice(stored));

    manager.initFromDatabase();

    Device loaded;
    ASSERT_TRUE(manager.getDevice("PRE_1", loaded));
    EXPECT_EQ(loaded.name, "stored");
    ASSERT_EQ(loaded.driver_types.size(), 1u);
    EXPECT_EQ(loaded.attached_drivers.size(), 1u);
}

// ---- 마지막 접속 IP ----

TEST_F(DeviceManagerIntegrationTest, TcpReconnectWithNewIpUpdatesMemoryAndDatabase) {
    ASSERT_TRUE(manager.addDevice("TCP_A1B2C3D4E5F6", "lamp", ProtocolType::TCP_DIY, {}, "192.168.0.50"));
    EXPECT_EQ(findInDatabase("TCP_A1B2C3D4E5F6").ip, "192.168.0.50");

    manager.onTcpConnected("TCP_A1B2C3D4E5F6", "192.168.0.77");

    Device inMemory;
    ASSERT_TRUE(manager.getDevice("TCP_A1B2C3D4E5F6", inMemory));
    EXPECT_EQ(inMemory.ip, "192.168.0.77");
    EXPECT_EQ(findInDatabase("TCP_A1B2C3D4E5F6").ip, "192.168.0.77");
}

TEST_F(DeviceManagerIntegrationTest, ReRegistrationWithoutIpKeepsStoredIp) {
    ASSERT_TRUE(manager.addDevice("TCP_A1B2C3D4E5F6", "lamp", ProtocolType::TCP_DIY, {}, "192.168.0.50"));
    ASSERT_TRUE(manager.addDevice("TCP_A1B2C3D4E5F6", "lamp2", ProtocolType::TCP_DIY, {}));
    EXPECT_EQ(findInDatabase("TCP_A1B2C3D4E5F6").ip, "192.168.0.50");
    Device inMemory;
    ASSERT_TRUE(manager.getDevice("TCP_A1B2C3D4E5F6", inMemory));
    EXPECT_EQ(inMemory.ip, "192.168.0.50") << "메모리(E1)와 DB가 같아야 한다";
}

TEST_F(DeviceManagerIntegrationTest, CommissioningStoresConnectionIp) {
    tcpFake.commissionResult = Result<CommissionOutcome>::success(CommissionOutcome{"TCP_A1B2C3D4E5F6", "192.168.0.60"});
    ASSERT_TRUE(commissionVia(manager, &tcpFake, ProtocolType::TCP_DIY, "lamp", ""));
    EXPECT_EQ(findInDatabase("TCP_A1B2C3D4E5F6").ip, "192.168.0.60");
    Device inMemory;
    ASSERT_TRUE(manager.getDevice("TCP_A1B2C3D4E5F6", inMemory));
    EXPECT_EQ(inMemory.ip, "192.168.0.60");
}

// 시작 때 메모리에 올리기 전에 접속하면 DB만 바뀌고, 로드하면 그 값이 보인다
TEST_F(DeviceManagerIntegrationTest, ConnectionBeforeLoadUpdatesDatabaseOnly) {
    Device stored("TCP_A1B2C3D4E5F6", "lamp", ProtocolType::TCP_DIY);
    stored.ip = "192.168.0.50";
    ASSERT_TRUE(database.insertDevice(stored));

    manager.onTcpConnected("TCP_A1B2C3D4E5F6", "192.168.0.88");
    EXPECT_TRUE(manager.getAllDevices().empty());
    manager.initFromDatabase();

    Device loaded;
    ASSERT_TRUE(manager.getDevice("TCP_A1B2C3D4E5F6", loaded));
    EXPECT_EQ(loaded.ip, "192.168.0.88");
}

TEST_F(DeviceManagerIntegrationTest, HiddenDeviceIpIsNotUpdated) {
    ASSERT_TRUE(manager.addDevice("TCP_A1B2C3D4E5F6", "lamp", ProtocolType::TCP_DIY, {}, "192.168.0.50"));
    ASSERT_TRUE(manager.removeDevice("TCP_A1B2C3D4E5F6").ok());

    manager.onTcpConnected("TCP_A1B2C3D4E5F6", "192.168.0.99");
    EXPECT_TRUE(findInDatabase("TCP_A1B2C3D4E5F6").id.empty()) << "숨긴 기기를 되살리면 안 된다";

    // ip 없이 재등록하면 저장된 ip가 보존되므로, 숨긴 동안 바뀌지 않았는지 볼 수 있다
    ASSERT_TRUE(manager.addDevice("TCP_A1B2C3D4E5F6", "lamp", ProtocolType::TCP_DIY, {}));
    EXPECT_EQ(findInDatabase("TCP_A1B2C3D4E5F6").ip, "192.168.0.50");
}

TEST_F(DeviceManagerIntegrationTest, LegacyArdIdLoadedFromDatabaseLogsReRegistrationWarning) {
    ASSERT_TRUE(database.insertDevice(Device("ARD_192.168.0.10", "old switch", ProtocolType::TCP_DIY)));
    ASSERT_TRUE(database.insertDevice(Device("TCP_A1B2C3D4E5F6", "new switch", ProtocolType::TCP_DIY)));
    ::testing::internal::CaptureStderr();
    manager.initFromDatabase();
    const std::string log = ::testing::internal::GetCapturedStderr();
    EXPECT_NE(log.find("옛 기기 ID(TCP_DIY, ARD_192.168.0.10)"), std::string::npos) << log;
    EXPECT_EQ(log.find("옛 기기 ID(TCP_DIY, TCP_"), std::string::npos);
    EXPECT_EQ(manager.getAllDevices().size(), 2u);  // 자동 이전·삭제 없음
}

// 수락 스레드의 접속 알림과 목록 조회·상태 변경이 겹쳐도 경쟁이 없다(TSan)
TEST_F(DeviceManagerIntegrationTest, ConcurrentConnectionNotificationsAndReadsAreRaceFree) {
    ASSERT_TRUE(manager.addDevice("TCP_A1B2C3D4E5F6", "lamp", ProtocolType::TCP_DIY, {}));
    std::atomic<bool> stop{false};
    std::thread notifier([&] {
        for (int i = 0; i < 200; ++i) manager.onTcpConnected("TCP_A1B2C3D4E5F6", "10.0.0." + std::to_string(i % 250));
        stop = true;
    });
    while (!stop) {
        for (const auto& device : manager.getAllDevices()) EXPECT_FALSE(device.id.empty());
        manager.updateDeviceState("TCP_A1B2C3D4E5F6", "ON");
    }
    notifier.join();
    Device device;
    ASSERT_TRUE(manager.getDevice("TCP_A1B2C3D4E5F6", device));
    EXPECT_EQ(device.ip, "10.0.0.199");
    EXPECT_EQ(findInDatabase("TCP_A1B2C3D4E5F6").ip, "10.0.0.199");
}

TEST_F(DeviceManagerIntegrationTest, PeriodicTasksStopReturnsQuickly) {
    PeriodicTasks tasks(manager);
    tasks.start();

    const auto begin = std::chrono::steady_clock::now();
    tasks.stop();

    EXPECT_LT(std::chrono::steady_clock::now() - begin, std::chrono::seconds(1));
}

} // namespace

// ---- 지연 명령(스케줄러) ----

class DeviceManagerDelayedTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(database.init(":memory:"));
        tcpFake.reportedCapabilities = TcpProtocol::kDriverCapabilities;
        manager.registerDriver(ProtocolType::TCP_DIY, &tcpFake);
        deviceDrivers.registerDriver(DriverType::PC_DRIVER, [this]() {
            return std::make_shared<PCDriver>(&tcpFake);
        });
        ASSERT_TRUE(manager.addDevice("PC", "pc", ProtocolType::TCP_DIY, {DriverType::PC_DRIVER}));
        manager.updateDeviceState("PC", "ON");
    }
    // 시간을 흘리고 만기 작업을 실행한다(스케줄러 스레드는 켜지 않는다)
    void elapse(std::chrono::seconds amount) {
        clock.advance(amount);
        scheduler.tick(clock.steadyNow());
    }
    std::string storedState(const std::string& id) {
        for (const auto& device : database.loadActiveDevices()) {
            if (device.id == id) return device.state;
        }
        return "";
    }
    std::string stateOf(const std::string& id) {
        Device device;
        manager.getDevice(id, device);
        return device.state;
    }

    DatabaseManager database;
    DriverManager deviceDrivers;
    FakeClock clock;
    DelayedCommandScheduler scheduler{clock};
    DeviceManager manager{database, deviceDrivers, scheduler, clock};
    FakeProtocolDriver tcpFake;
};

TEST_F(DeviceManagerDelayedTest, OnDuringPendingOffCancelsTheOff) {
    ASSERT_EQ(manager.executeCommand("PC", DeviceCommand::turnOff()).outcome, CommandOutcome::Accepted);

    const auto onResult = manager.executeCommand("PC", DeviceCommand::turnOn());
    elapse(std::chrono::seconds(60));

    EXPECT_EQ(onResult.outcome, CommandOutcome::Succeeded);
    EXPECT_FALSE(scheduler.pending("PC").has_value());
    ASSERT_EQ(tcpFake.sentCommands.size(), 1u);
    EXPECT_EQ(tcpFake.sentCommands[0].second, DeviceCommand::turnOn()); // 만기에도 OFF는 가지 않는다
}

TEST_F(DeviceManagerDelayedTest, SecondOffSendsShutdownMessageOnceAndReturnsRemainingSeconds) {
    const auto first = manager.executeCommand("PC", DeviceCommand::turnOff());
    clock.advance(std::chrono::seconds(10));
    const auto second = manager.executeCommand("PC", DeviceCommand::turnOff());

    EXPECT_EQ(first.outcome, CommandOutcome::Accepted);
    EXPECT_EQ(first.delaySeconds, 45);
    EXPECT_EQ(second.outcome, CommandOutcome::Accepted);
    EXPECT_EQ(second.delaySeconds, 35);
    EXPECT_EQ(tcpFake.pcAgentMessages.size(), 1u);
}

TEST_F(DeviceManagerDelayedTest, RemovingDeviceCancelsPendingCommand) {
    manager.executeCommand("PC", DeviceCommand::turnOff());

    ASSERT_TRUE(manager.removeDevice("PC").ok());
    elapse(std::chrono::seconds(60));

    EXPECT_FALSE(scheduler.pending("PC").has_value());
    EXPECT_TRUE(tcpFake.sentCommands.empty());
}

TEST_F(DeviceManagerDelayedTest, DueCommandSuccessSetsStateOff) {
    manager.executeCommand("PC", DeviceCommand::turnOff());
    elapse(std::chrono::seconds(44));
    EXPECT_EQ(stateOf("PC"), "ON");
    EXPECT_TRUE(tcpFake.sentCommands.empty());

    elapse(std::chrono::seconds(1));

    EXPECT_EQ(stateOf("PC"), "OFF");
    ASSERT_EQ(tcpFake.sentCommands.size(), 1u);
    EXPECT_EQ(tcpFake.sentCommands[0].second, DeviceCommand::turnOff());
}

TEST_F(DeviceManagerDelayedTest, DueCommandFailureSetsStateOffline) {
    tcpFake.sendCommandResult = false;
    manager.executeCommand("PC", DeviceCommand::turnOff());

    elapse(std::chrono::seconds(45));

    EXPECT_EQ(stateOf("PC"), "OFFLINE");
}

TEST_F(DeviceManagerDelayedTest, FailureDuringShutdownIsCancelledAndKeepsState) {
    tcpFake.sendCommandResult = false;
    manager.beginShutdown();

    const auto result = manager.executeCommand("PC", DeviceCommand::turnOn());

    EXPECT_EQ(result.outcome, CommandOutcome::Failed);
    EXPECT_EQ(result.error.code, ErrorCode::Cancelled);
    EXPECT_EQ(stateOf("PC"), "ON");
    EXPECT_EQ(storedState("PC"), "ON"); // DB의 is_active도 그대로
}

TEST_F(DeviceManagerDelayedTest, DueCommandFailureDuringShutdownKeepsState) {
    tcpFake.sendCommandResult = false;
    manager.executeCommand("PC", DeviceCommand::turnOff());
    manager.beginShutdown();

    elapse(std::chrono::seconds(45));

    EXPECT_EQ(stateOf("PC"), "ON");
}

TEST_F(DeviceManagerDelayedTest, RefreshAndHealthCheckDoNotRecordOfflineDuringShutdown) {
    tcpFake.stateToReturn = "OFFLINE";
    manager.beginShutdown();

    const auto refreshed = manager.refreshState("PC", true);
    manager.runHealthCheck();

    EXPECT_FALSE(refreshed.ok());
    EXPECT_EQ(stateOf("PC"), "ON");
    EXPECT_TRUE(tcpFake.energyReadIds.empty());
}

TEST_F(DeviceManagerDelayedTest, RefreshReturningUnknownDuringShutdownIsCancelled) {
    tcpFake.stateToReturn = "UNKNOWN"; // 취소된 Matter 조회가 돌려주는 값
    manager.beginShutdown();

    const auto refreshed = manager.refreshState("PC", true);

    EXPECT_FALSE(refreshed.ok());
    EXPECT_EQ(refreshed.error.code, ErrorCode::Cancelled);
    EXPECT_EQ(stateOf("PC"), "ON");
}

TEST_F(DeviceManagerDelayedTest, UnknownStateOutsideShutdownStaysSuccessful) {
    tcpFake.stateToReturn = "UNKNOWN";

    const auto refreshed = manager.refreshState("PC", true);

    ASSERT_TRUE(refreshed.ok());
    EXPECT_EQ(*refreshed.value, "UNKNOWN");
}

TEST_F(DeviceManagerDelayedTest, OffAfterSchedulerStoppedFailsAsCancelled) {
    manager.beginShutdown();
    scheduler.stopAndCancelAll();

    const auto result = manager.executeCommand("PC", DeviceCommand::turnOff());

    EXPECT_EQ(result.outcome, CommandOutcome::Failed);
    EXPECT_EQ(result.error.code, ErrorCode::Cancelled);
    EXPECT_TRUE(tcpFake.sentCommands.empty());
    EXPECT_TRUE(tcpFake.pcAgentMessages.empty()); // 종료 중에는 PC 종료 메시지도 보내지 않는다
}

// 삭제·재등록·예약·만기가 동시에 반복돼도 데이터 경쟁이 없고, 끝난 뒤 남은 예약이 없다(TSan에서 의미가 크다)
TEST_F(DeviceManagerDelayedTest, ConcurrentRemoveScheduleAndTickAreRaceFree) {
    std::atomic<bool> done{false};
    std::thread ticker([&] {
        while (!done) {
            clock.advance(std::chrono::seconds(10));
            scheduler.tick(clock.steadyNow());
        }
    });
    std::thread controller([&] {
        for (int i = 0; i < 300; ++i) manager.executeCommand("PC", DeviceCommand::turnOff());
    });
    for (int i = 0; i < 300; ++i) {
        manager.removeDevice("PC");
        manager.addDevice("PC", "pc", ProtocolType::TCP_DIY, {DriverType::PC_DRIVER});
    }
    controller.join();
    done = true;
    ticker.join();

    manager.removeDevice("PC");
    elapse(std::chrono::seconds(60));
    EXPECT_FALSE(scheduler.pending("PC").has_value());
}
