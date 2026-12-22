#pragma once
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// 사용자가 정하는 예약 내용. 시각·요일은 한국 표준시(+09:00 고정)다
struct ScheduleInput {
    std::string deviceId;
    bool turnOn = false;     // true=켜기, false=끄기
    int minuteOfDay = 0;     // 0~1439
    unsigned daysMask = 0;   // 비트 0=월요일 … 6=일요일, 하나 이상
    bool enabled = true;
};

struct Schedule {
    int64_t scheduleId = 0;
    ScheduleInput input;
    // 이 시각(UTC, DB 형식)까지의 예약 시점은 이미 처리했다. 만들거나 고친 시각에서 시작해 실행할 때마다 앞으로 간다.
    // 날짜만 기억하면 오늘 실행된 예약을 더 늦은 시각으로 고쳤을 때 오늘 다시 실행되지 않는다
    std::string handledUntilUtc;
    std::string lastRunDate; // 마지막 실행 날짜(+09:00, YYYY-MM-DD). 없으면 빈 문자열
    std::string lastResult;  // SUCCEEDED·ACCEPTED·오류 코드. 아직 없으면 빈 문자열
};

// 예약이 실행돼야 하는 한 시점
struct ScheduleOccurrence {
    std::string utcText;   // DB 형식
    std::string localDate; // YYYY-MM-DD(+09:00)
};

// 예약 시각 계산. 시계를 읽지 않는 순수 함수다
namespace ScheduleRules {
    // 서버가 잠깐 꺼져 있던 예약은 이 안이면 늦게라도 실행하고, 더 지났으면 건너뛴다
    constexpr std::chrono::minutes kLateRunLimit{2};

    std::string formatTime(int minuteOfDay);                       // "07:30"
    std::optional<int> parseTime(const std::string& text);         // "HH:MM"(두 자리씩)만
    std::vector<std::string> dayNames(unsigned daysMask);          // {"MON", "TUE"}
    std::optional<unsigned> dayBit(const std::string& name);       // "MON" -> 1

    // 지금 실행해야 할 시점. 꺼진 예약, 이미 처리한 시점, 너무 늦은 시점이면 nullopt
    std::optional<ScheduleOccurrence> dueOccurrence(const Schedule& schedule, std::chrono::system_clock::time_point now);
}
