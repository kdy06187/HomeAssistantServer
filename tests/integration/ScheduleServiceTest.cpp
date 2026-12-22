#include <gtest/gtest.h>
#include "CommissioningService.hpp"
#include "DatabaseManager.hpp"
#include "DeviceManager.hpp"
#include "DriverManager.hpp"
#include "HTTPServer.hpp"
#include "PCDriver.hpp"
#include "ScheduleService.hpp"
#include "UtcTime.hpp"
#include "fakes/FakeClock.hpp"
#include "fakes/FakeProtocolDriver.hpp"
#include "httplib.h"
#include "json.hpp"
#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <unistd.h>

using namespace std::chrono_literals;
using json = nlohmann::json;

namespace {

constexpr unsigned kEveryDay = 0x7f;
constexpr unsigned kTuesday = 1u << 1;

// 시작 시각: 화요일 07:00(+09:00)
class ScheduleServiceTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(database.init(":memory:"));
        manager.registerDriver(ProtocolType::TCP_DIY, &tcpFake);
        deviceDrivers.registerDriver(DriverType::PC_DRIVER, [this]() { return std::make_shared<PCDriver>(&tcpFake); });
        ASSERT_TRUE(manager.addDevice("LAMP", "lamp", ProtocolType::TCP_DIY, {}));
        ASSERT_TRUE(manager.addDevice("PC", "pc", ProtocolType::TCP_DIY, {DriverType::PC_DRIVER}));
    }
    static ScheduleInput at(const std::string& time, bool turnOn, const std::string& deviceId = "LAMP",
                            unsigned daysMask = kEveryDay) {
        return ScheduleInput{deviceId, turnOn, *ScheduleRules::parseTime(time), daysMask, true};
    }
    int64_t add(const ScheduleInput& input) {
        const auto created = service.create(input);
        EXPECT_TRUE(created.ok());
        return created.ok() ? created.value->scheduleId : 0;
    }
    Schedule find(int64_t scheduleId) {
        const auto schedules = service.list();
        for (const auto& schedule : *schedules.value) if (schedule.scheduleId == scheduleId) return schedule;
        ADD_FAILURE() << "예약 없음 " << scheduleId;
        return {};
    }

    DatabaseManager database;
    DriverManager deviceDrivers;
    FakeClock clock{std::chrono::steady_clock::time_point{}, *UtcTime::fromDbText("2026-12-21 22:00:00")};
    DelayedCommandScheduler scheduler{clock};
    DeviceManager manager{database, deviceDrivers, scheduler, clock};
    FakeProtocolDriver tcpFake;
    ScheduleService service{database, manager, clock};
};

TEST_F(ScheduleServiceTest, RunsOnceAtTheTimeAndAgainNextDay) {
    const auto id = add(at("07:30", true));
    service.runDue();
    EXPECT_TRUE(tcpFake.sentCommands.empty());

    clock.advance(30min);
    service.runDue();
    clock.advance(1min);
    service.runDue();
    ASSERT_EQ(tcpFake.sentCommands.size(), 1u);
    EXPECT_EQ(tcpFake.sentCommands[0].first, "LAMP");
    EXPECT_EQ(tcpFake.sentCommands[0].second, DeviceCommand::turnOn());
    EXPECT_EQ(find(id).lastRunDate, "2026-12-22");
    EXPECT_EQ(find(id).lastResult, "SUCCEEDED");

    clock.advance(24h);
    service.runDue();
    EXPECT_EQ(tcpFake.sentCommands.size(), 2u);
    EXPECT_EQ(find(id).lastRunDate, "2026-12-23");
}

TEST_F(ScheduleServiceTest, SkipsWhenMoreThanTwoMinutesLateOrOnOtherDay) {
    const auto late = add(at("07:30", true));
    add(at("07:40", true, "LAMP", kEveryDay & ~kTuesday));
    clock.advance(33min);
    service.runDue();
    clock.advance(7min);
    service.runDue();
    EXPECT_TRUE(tcpFake.sentCommands.empty());
    EXPECT_EQ(find(late).lastRunDate, "");
}

// 서비스를 새로 만들어도(서버 재시작) 같은 시점을 두 번 실행하지 않는다
TEST_F(ScheduleServiceTest, RestartWithinLateLimitDoesNotRunTwice) {
    add(at("07:30", true));
    clock.advance(30min);
    service.runDue();
    clock.advance(30s);
    ScheduleService restarted(database, manager, clock);
    restarted.runDue();
    EXPECT_EQ(tcpFake.sentCommands.size(), 1u);
}

// 오늘 이미 실행한 예약을 더 늦은 시각으로 고치면 오늘 다시 실행한다. 지난 시각으로 고치면 실행하지 않는다
TEST_F(ScheduleServiceTest, EditedScheduleRunsAtNewTimeButNeverRetroactively) {
    const auto id = add(at("07:30", true));
    clock.advance(30min);
    service.runDue();
    ASSERT_EQ(tcpFake.sentCommands.size(), 1u);

    clock.advance(30s);
    ASSERT_TRUE(service.update(id, at("07:30", false)).ok());
    service.runDue();
    EXPECT_EQ(tcpFake.sentCommands.size(), 1u);

    ASSERT_TRUE(service.update(id, at("08:00", false)).ok());
    clock.advance(29min + 30s);
    service.runDue();
    ASSERT_EQ(tcpFake.sentCommands.size(), 2u);
    EXPECT_EQ(tcpFake.sentCommands[1].second, DeviceCommand::turnOff());
}

// 목록을 읽은 뒤 고치거나 지운 예약은 처리 표시 단계에서 걸러진다
TEST_F(ScheduleServiceTest, ClaimFailsWhenEditedDeletedOrAlreadyClaimed) {
    const auto id = add(at("07:30", true));
    const ScheduleOccurrence occurrence{"2026-12-21 22:30:00", "2026-12-22"};
    clock.advance(30min + 5s);
    EXPECT_TRUE(database.claimScheduleRun(id, occurrence));
    EXPECT_FALSE(database.claimScheduleRun(id, occurrence));

    const auto edited = add(at("07:31", true));
    ASSERT_TRUE(service.update(edited, at("07:30", true)).ok());
    EXPECT_FALSE(database.claimScheduleRun(edited, occurrence));
    ASSERT_TRUE(service.remove(edited).ok());
    EXPECT_FALSE(database.claimScheduleRun(edited, {"2026-12-22 22:30:00", "2026-12-23"}));
}

TEST_F(ScheduleServiceTest, CatchUpRunsInTimeOrderNotIdOrder) {
    add(at("07:31", false));
    add(at("07:30", true));
    clock.advance(31min);
    service.runDue();
    ASSERT_EQ(tcpFake.sentCommands.size(), 2u);
    EXPECT_EQ(tcpFake.sentCommands[0].second, DeviceCommand::turnOn());
    EXPECT_EQ(tcpFake.sentCommands[1].second, DeviceCommand::turnOff());
}

// PC 끄기: 신호를 받으면 지연 수락, 못 받으면 강제하지 않고 전원을 유지한다
TEST_F(ScheduleServiceTest, PcOffIsAcceptedOrRefusedButNeverForced) {
    manager.updateDeviceState("PC", "ON");
    tcpFake.pcAgentResult = Status::failure(ErrorCode::DeviceUnreachable, "no agent");
    const auto refused = add(at("07:30", false, "PC"));
    const auto accepted = add(at("07:40", false, "PC"));
    clock.advance(30min);
    service.runDue();
    EXPECT_EQ(find(refused).lastResult, "PC_AGENT_UNAVAILABLE");
    EXPECT_FALSE(scheduler.pending("PC"));

    tcpFake.pcAgentResult = Status::success();
    clock.advance(10min);
    service.runDue();
    EXPECT_EQ(find(accepted).lastResult, "ACCEPTED");
    EXPECT_TRUE(scheduler.pending("PC"));
    EXPECT_TRUE(tcpFake.sentCommands.empty());
}

TEST_F(ScheduleServiceTest, FailureAndExceptionAreRecordedAndOthersStillRun) {
    const auto failed = add(at("07:30", true));
    tcpFake.sendCommandResult = false;
    clock.advance(30min);
    service.runDue();
    EXPECT_EQ(find(failed).lastResult, "DEVICE_UNREACHABLE");

    const auto thrown = add(at("07:40", true));
    const auto blocked = add(at("07:40", false, "PC"));
    manager.updateDeviceState("PC", "OFF");
    tcpFake.throwOnSendCommand = true;
    clock.advance(10min);
    service.runDue();
    EXPECT_EQ(find(thrown).lastResult, "INTERNAL_ERROR");
    EXPECT_EQ(find(blocked).lastResult, "COMMAND_BLOCKED");
}

TEST_F(ScheduleServiceTest, HiddenDeviceSchedulesDisappearAndComeBackOnRestore) {
    const auto id = add(at("07:30", true));
    ASSERT_TRUE(manager.removeDevice("LAMP").ok());
    EXPECT_TRUE(service.list().value->empty());
    EXPECT_EQ(service.update(id, at("07:30", true)).error.code, ErrorCode::ScheduleNotFound);
    EXPECT_EQ(service.create(at("07:30", true)).error.code, ErrorCode::DeviceNotFound);
    clock.advance(30min);
    service.runDue();
    EXPECT_TRUE(tcpFake.sentCommands.empty());

    ASSERT_TRUE(manager.addDevice("LAMP", "lamp", ProtocolType::TCP_DIY, {}));
    EXPECT_EQ(service.list().value->size(), 1u);
}

TEST_F(ScheduleServiceTest, PurgingDeviceDeletesItsSchedules) {
    add(at("07:30", true));
    const auto kept = add(at("07:30", true, "PC"));
    ASSERT_TRUE(manager.removeDevice("LAMP").ok());
    ASSERT_TRUE(database.purgeDeviceRecords("LAMP").ok());
    ASSERT_TRUE(manager.addDevice("LAMP", "lamp", ProtocolType::TCP_DIY, {}));
    ASSERT_EQ(service.list().value->size(), 1u);
    EXPECT_EQ(service.list().value->front().scheduleId, kept);
}

TEST_F(ScheduleServiceTest, LimitIsFifty) {
    for (int i = 0; i < ScheduleService::kMaxSchedules; ++i) add(at("07:30", true));
    EXPECT_EQ(service.create(at("07:30", true)).error.code, ErrorCode::ScheduleLimit);
    ASSERT_TRUE(service.remove(1).ok());
    EXPECT_TRUE(service.create(at("07:30", true)).ok());
}

TEST_F(ScheduleServiceTest, StopReturnsQuicklyAndCanBeRepeated) {
    service.start();
    const auto started = std::chrono::steady_clock::now();
    service.stop();
    service.stop();
    EXPECT_LT(std::chrono::steady_clock::now() - started, 1s);
}

// 예약은 파일에 남아 서버를 다시 켜도 그대로다
TEST(ScheduleStorageTest, SurvivesReopenWithoutSchemaVersionChange) {
    namespace fs = std::filesystem;
    const fs::path path = fs::temp_directory_path() / ("hac_schedule_" + std::to_string(::getpid()) + ".db");
    fs::remove(path);
    {
        DatabaseManager database;
        ASSERT_TRUE(database.init(path.string()));
        ASSERT_TRUE(database.insertDevice(Device("D", "lamp", ProtocolType::TCP_DIY)));
        ASSERT_TRUE(database.insertSchedule(ScheduleInput{"D", true, 450, kTuesday, false}, "2026-12-21 22:00:00", 50).ok());
    }
    DatabaseManager reopened;
    ASSERT_TRUE(reopened.init(path.string()));
    const auto schedules = reopened.loadSchedules();
    ASSERT_TRUE(schedules.ok());
    ASSERT_EQ(schedules.value->size(), 1u);
    const ScheduleInput& input = schedules.value->front().input;
    EXPECT_EQ(input.deviceId, "D");
    EXPECT_TRUE(input.turnOn);
    EXPECT_EQ(input.minuteOfDay, 450);
    EXPECT_EQ(input.daysMask, kTuesday);
    EXPECT_FALSE(input.enabled);
    reopened.close();
    fs::remove(path);
}

// ---- HTTP ----

class ScheduleHttpTest : public ScheduleServiceTest {
protected:
    void SetUp() override {
        ScheduleServiceTest::SetUp();
        server = std::make_unique<HTTPServer>(manager, commissioning, kToken, 0, "127.0.0.1", &service);
        ASSERT_TRUE(server->start());
        ASSERT_TRUE(server->waitUntilReady(3s));
        client = std::make_unique<httplib::Client>("127.0.0.1", server->boundPort());
    }
    void TearDown() override {
        client.reset();
        server->stop();
    }
    static std::string errorCodeOf(const httplib::Result& response) {
        return json::parse(response->body)["error"]["code"].get<std::string>();
    }

    const std::string kToken = "test-token-0123456789abcdef0123456789";
    const httplib::Headers headers{{"Authorization", "Bearer " + kToken}};
    const std::string kBody = R"({"deviceId":"LAMP","command":"ON","time":"07:30","days":["TUE","MON"],"enabled":true})";
    CommissioningService commissioning{manager, {}, clock};
    std::unique_ptr<HTTPServer> server;
    std::unique_ptr<httplib::Client> client;
};

TEST_F(ScheduleHttpTest, CreateListUpdateDelete) {
    auto created = client->Post("/api/schedules", headers, kBody, "application/json");
    ASSERT_TRUE(created);
    EXPECT_EQ(created->status, 201);
    const json expected = json::parse(R"({"scheduleId":1,"deviceId":"LAMP","command":"ON","time":"07:30",
        "days":["MON","TUE"],"enabled":true,"lastRunDate":null,"lastResult":null})");
    EXPECT_EQ(json::parse(created->body), expected);

    clock.advance(30min);
    service.runDue();
    auto listed = client->Get("/api/schedules", headers);
    ASSERT_TRUE(listed);
    EXPECT_EQ(listed->status, 200);
    json afterRun = expected;
    afterRun["lastRunDate"] = "2026-12-22";
    afterRun["lastResult"] = "SUCCEEDED";
    EXPECT_EQ(json::parse(listed->body), (json{{"schedules", json::array({afterRun})}}));

    auto updated = client->Put("/api/schedules/1", headers,
        R"({"deviceId":"PC","command":"OFF","time":"23:00","days":["SUN"],"enabled":false})", "application/json");
    ASSERT_TRUE(updated);
    EXPECT_EQ(updated->status, 200);
    EXPECT_EQ(json::parse(updated->body)["deviceId"], "PC");
    EXPECT_EQ(json::parse(updated->body)["enabled"], false);

    auto removed = client->Delete("/api/schedules/1", headers);
    ASSERT_TRUE(removed);
    EXPECT_EQ(removed->status, 200);
    EXPECT_EQ(json::parse(removed->body), json::parse(R"({"scheduleId":1})"));
    EXPECT_EQ(json::parse(client->Get("/api/schedules", headers)->body), json::parse(R"({"schedules":[]})"));
}

TEST_F(ScheduleHttpTest, ErrorsUseContractCodes) {
    auto badBody = client->Post("/api/schedules", headers, R"({"deviceId":"LAMP"})", "application/json");
    ASSERT_TRUE(badBody);
    EXPECT_EQ(badBody->status, 400);
    EXPECT_EQ(errorCodeOf(badBody), "INVALID_REQUEST");

    auto unknownDevice = client->Post("/api/schedules", headers,
        R"({"deviceId":"NOPE","command":"ON","time":"07:30","days":["MON"],"enabled":true})", "application/json");
    ASSERT_TRUE(unknownDevice);
    EXPECT_EQ(unknownDevice->status, 404);
    EXPECT_EQ(errorCodeOf(unknownDevice), "DEVICE_NOT_FOUND");

    for (const char* path : {"/api/schedules/99", "/api/schedules/abc"}) {
        auto put = client->Put(path, headers, kBody, "application/json");
        ASSERT_TRUE(put) << path;
        EXPECT_EQ(put->status, 404) << path;
        EXPECT_EQ(errorCodeOf(put), "SCHEDULE_NOT_FOUND") << path;
        auto removed = client->Delete(path, headers);
        ASSERT_TRUE(removed) << path;
        EXPECT_EQ(removed->status, 404) << path;
        EXPECT_EQ(errorCodeOf(removed), "SCHEDULE_NOT_FOUND") << path;
    }

    for (int i = 0; i < ScheduleService::kMaxSchedules; ++i) add(at("07:30", true));
    auto overLimit = client->Post("/api/schedules", headers, kBody, "application/json");
    ASSERT_TRUE(overLimit);
    EXPECT_EQ(overLimit->status, 409);
    EXPECT_EQ(errorCodeOf(overLimit), "SCHEDULE_LIMIT");
}

TEST_F(ScheduleHttpTest, EveryScheduleRouteRequiresToken) {
    EXPECT_EQ(client->Get("/api/schedules")->status, 401);
    EXPECT_EQ(client->Post("/api/schedules", kBody, "application/json")->status, 401);
    EXPECT_EQ(client->Put("/api/schedules/1", kBody, "application/json")->status, 401);
    EXPECT_EQ(client->Delete("/api/schedules/1")->status, 401);
    EXPECT_TRUE(service.list().value->empty());
}

}  // namespace
