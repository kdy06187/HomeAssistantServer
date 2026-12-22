#include "Schedule.hpp"
#include "EnergyAggregation.hpp"
#include "UtcTime.hpp"
#include <array>
#include <cstdio>

namespace {
constexpr std::array<const char*, 7> kDayNames{"MON", "TUE", "WED", "THU", "FRI", "SAT", "SUN"};
constexpr int64_t kSecondsPerDay = 86400;
constexpr int64_t kLocalOffsetSeconds = EnergyAggregation::kUtcOffsetHours * 3600;

int64_t floorDiv(int64_t value, int64_t divisor) {
    return value / divisor - (value % divisor < 0 ? 1 : 0);
}

// 1970-01-01은 목요일이다
int weekdayOf(int64_t localDay) {
    return static_cast<int>(((localDay + 3) % 7 + 7) % 7);
}
}  // namespace

std::string ScheduleRules::formatTime(int minuteOfDay) {
    char buffer[16];
    std::snprintf(buffer, sizeof(buffer), "%02d:%02d", minuteOfDay / 60, minuteOfDay % 60);
    return buffer;
}

std::optional<int> ScheduleRules::parseTime(const std::string& text) {
    if (text.size() != 5 || text[2] != ':') return std::nullopt;
    for (const std::size_t i : {0, 1, 3, 4}) {
        if (text[i] < '0' || text[i] > '9') return std::nullopt;
    }
    const int hour = (text[0] - '0') * 10 + (text[1] - '0');
    const int minute = (text[3] - '0') * 10 + (text[4] - '0');
    if (hour > 23 || minute > 59) return std::nullopt;
    return hour * 60 + minute;
}

std::vector<std::string> ScheduleRules::dayNames(unsigned daysMask) {
    std::vector<std::string> names;
    for (std::size_t i = 0; i < kDayNames.size(); ++i) {
        if (daysMask & (1u << i)) names.emplace_back(kDayNames[i]);
    }
    return names;
}

std::optional<unsigned> ScheduleRules::dayBit(const std::string& name) {
    for (std::size_t i = 0; i < kDayNames.size(); ++i) {
        if (name == kDayNames[i]) return 1u << i;
    }
    return std::nullopt;
}

std::optional<ScheduleOccurrence> ScheduleRules::dueOccurrence(const Schedule& schedule,
                                                               std::chrono::system_clock::time_point now) {
    if (!schedule.input.enabled) return std::nullopt;
    const int64_t nowSeconds = std::chrono::floor<std::chrono::seconds>(now).time_since_epoch().count();
    const int64_t lateLimit = std::chrono::seconds(kLateRunLimit).count();
    const int64_t today = floorDiv(nowSeconds + kLocalOffsetSeconds, kSecondsPerDay);
    // 자정 직후에는 어제 23:59 예약이 아직 2분 안일 수 있다
    for (const int64_t day : {today, today - 1}) {
        if (!(schedule.input.daysMask & (1u << weekdayOf(day)))) continue;
        const int64_t occurrence = day * kSecondsPerDay + schedule.input.minuteOfDay * 60 - kLocalOffsetSeconds;
        if (occurrence > nowSeconds || nowSeconds - occurrence > lateLimit) continue;
        const std::string utcText = UtcTime::toDbTextFromEpochSeconds(occurrence);
        if (utcText <= schedule.handledUntilUtc) continue; // 같은 형식의 문자열은 사전순이 시각순이다
        return ScheduleOccurrence{utcText, EnergyAggregation::formatDate(EnergyAggregation::civilFromDays(day))};
    }
    return std::nullopt;
}
