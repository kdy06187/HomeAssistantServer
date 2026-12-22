#include <gtest/gtest.h>
#include "RequestValidation.hpp"
#include "Schedule.hpp"
#include "UtcTime.hpp"
#include "json.hpp"

using json = nlohmann::json;

namespace {

constexpr unsigned kMonday = 1u << 0;
constexpr unsigned kTuesday = 1u << 1;
constexpr unsigned kSunday = 1u << 6;

Schedule makeSchedule(int minuteOfDay, unsigned daysMask) {
    Schedule schedule;
    schedule.input.deviceId = "D";
    schedule.input.minuteOfDay = minuteOfDay;
    schedule.input.daysMask = daysMask;
    schedule.handledUntilUtc = "2026-01-01 00:00:00";
    return schedule;
}

std::optional<ScheduleOccurrence> dueAt(const Schedule& schedule, const char* utc) {
    return ScheduleRules::dueOccurrence(schedule, *UtcTime::fromDbText(utc));
}

// 화요일 07:30(+09:00)은 UTC로 월요일 22:30이다. 요일을 UTC로 보면 틀린다
TEST(ScheduleRules, DueUsesKoreanWeekdayAndTime) {
    const auto due = dueAt(makeSchedule(7 * 60 + 30, kTuesday), "2026-12-21 22:30:00");
    ASSERT_TRUE(due);
    EXPECT_EQ(due->utcText, "2026-12-21 22:30:00");
    EXPECT_EQ(due->localDate, "2026-12-22");
    EXPECT_FALSE(dueAt(makeSchedule(7 * 60 + 30, kMonday), "2026-12-21 22:30:00"));
}

TEST(ScheduleRules, DueOnlyWithinTwoMinutesAfterTheTime) {
    const auto schedule = makeSchedule(7 * 60 + 30, kTuesday);
    EXPECT_FALSE(dueAt(schedule, "2026-12-21 22:29:59"));
    EXPECT_TRUE(dueAt(schedule, "2026-12-21 22:32:00"));
    EXPECT_FALSE(dueAt(schedule, "2026-12-21 22:32:01"));
}

// 월요일 23:59 예약을 화요일 00:00:30에 확인해도 월요일 것으로 실행한다
TEST(ScheduleRules, LateRunCrossesMidnight) {
    const auto due = dueAt(makeSchedule(23 * 60 + 59, kMonday), "2026-12-21 15:00:30");
    ASSERT_TRUE(due);
    EXPECT_EQ(due->localDate, "2026-12-21");
    EXPECT_FALSE(dueAt(makeSchedule(23 * 60 + 59, kTuesday), "2026-12-21 15:00:30"));
    // 일요일 → 월요일 경계
    EXPECT_TRUE(dueAt(makeSchedule(23 * 60 + 59, kSunday), "2026-12-20 15:00:30"));
}

TEST(ScheduleRules, HandledOrDisabledIsNotDue) {
    auto schedule = makeSchedule(7 * 60 + 30, kTuesday);
    schedule.handledUntilUtc = "2026-12-21 22:30:00";
    EXPECT_FALSE(dueAt(schedule, "2026-12-21 22:30:30"));
    schedule.handledUntilUtc = "2026-12-21 22:29:59";
    EXPECT_TRUE(dueAt(schedule, "2026-12-21 22:30:30"));
    schedule.input.enabled = false;
    EXPECT_FALSE(dueAt(schedule, "2026-12-21 22:30:30"));
}

TEST(ScheduleRules, TimeAndDayTextRoundTrip) {
    EXPECT_EQ(ScheduleRules::parseTime("00:00"), 0);
    EXPECT_EQ(ScheduleRules::parseTime("23:59"), 1439);
    EXPECT_EQ(ScheduleRules::formatTime(450), "07:30");
    for (const char* bad : {"", "7:30", "24:00", "12:60", "12-30", "12:3a", "12:300", " 7:30"}) {
        EXPECT_FALSE(ScheduleRules::parseTime(bad)) << bad;
    }
    EXPECT_EQ(ScheduleRules::dayNames(kSunday | kMonday), (std::vector<std::string>{"MON", "SUN"}));
    EXPECT_EQ(ScheduleRules::dayBit("SUN"), kSunday);
    EXPECT_FALSE(ScheduleRules::dayBit("mon"));
}

TEST(ScheduleRequestValidation, AcceptsFullBodyAndRejectsEachBrokenField) {
    const json good = json::parse(R"({"deviceId":"D","command":"OFF","time":"07:30","days":["TUE","MON"],"enabled":false})");
    const auto parsed = RequestValidation::parseSchedule(good);
    ASSERT_TRUE(parsed.ok());
    EXPECT_FALSE(parsed.value->turnOn);
    EXPECT_EQ(parsed.value->minuteOfDay, 450);
    EXPECT_EQ(parsed.value->daysMask, kMonday | kTuesday);
    EXPECT_FALSE(parsed.value->enabled);

    for (const char* key : {"deviceId", "command", "time", "days", "enabled"}) {
        json missing = good;
        missing.erase(key);
        EXPECT_EQ(RequestValidation::parseSchedule(missing).error.code, ErrorCode::InvalidRequest) << key;
        json wrongType = good;
        wrongType[key] = 1;
        EXPECT_FALSE(RequestValidation::parseSchedule(wrongType).ok()) << key;
    }
    const std::vector<std::pair<const char*, json>> badValues = {
        {"deviceId", ""}, {"command", "on"}, {"time", "7:30"}, {"days", json::array()},
        {"days", json::array({"MON", "MON"})}, {"days", json::array({"월"})}, {"days", json::array({1})}, {"enabled", "true"}};
    for (const auto& [key, value] : badValues) {
        json bad = good;
        bad[key] = value;
        EXPECT_FALSE(RequestValidation::parseSchedule(bad).ok()) << key << " " << value;
    }
}

TEST(ScheduleRequestValidation, ScheduleIdIsPositiveInteger) {
    EXPECT_EQ(RequestValidation::parseScheduleId("12"), 12);
    for (const char* bad : {"", "0", "-1", "1a", "1.5", "9999999999999999999"}) {
        EXPECT_FALSE(RequestValidation::parseScheduleId(bad)) << bad;
    }
}

}  // namespace
