#include "ScheduleService.hpp"
#include "DatabaseManager.hpp"
#include "DeviceCommand.hpp"
#include "DeviceManager.hpp"
#include "ErrorMapping.hpp"
#include "RequestValidation.hpp"
#include "UtcTime.hpp"
#include <algorithm>
#include <iostream>
#include <utility>

ScheduleService::ScheduleService(DatabaseManager& database, DeviceManager& devices, const Clock& clock)
    : database_(database), devices_(devices), clock_(clock) {}

ScheduleService::~ScheduleService() {
    stop();
}

void ScheduleService::start() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (isRunning_) return;
        isRunning_ = true;
        stopRequested_ = false;
    }
    thread_ = std::thread(&ScheduleService::run, this);
    std::cout << "[ScheduleService] 예약 실행 시작 (시각 기준 +09:00)" << std::endl;
}

void ScheduleService::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!isRunning_) return;
        isRunning_ = false;
        stopRequested_ = true;
    }
    wakeUp_.notify_all();
    if (thread_.joinable()) thread_.join();
    std::cout << "[ScheduleService] 예약 실행 종료" << std::endl;
}

bool ScheduleService::isStopping() {
    std::lock_guard<std::mutex> lock(mutex_);
    return stopRequested_;
}

void ScheduleService::run() {
    std::chrono::milliseconds wait = kStartupDelay;
    while (true) {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (wakeUp_.wait_for(lock, wait, [this] { return stopRequested_; })) return;
        }
        try {
            runDue();
        } catch (const std::exception& e) {
            std::cerr << "[ScheduleService] 예약 확인 예외, 다음 분에 다시 시도 (" << RequestValidation::sanitizeForLog(e.what()) << ")" << std::endl;
        }
        // 예약은 분 단위이므로 다음 정각 분에 깨어난다
        const auto now = clock_.utcNow();
        const auto nextMinute = std::chrono::floor<std::chrono::minutes>(now) + std::chrono::minutes(1);
        wait = std::chrono::ceil<std::chrono::milliseconds>(nextMinute - now);
    }
}

Result<std::vector<Schedule>> ScheduleService::list() {
    return database_.loadSchedules();
}
Result<Schedule> ScheduleService::create(const ScheduleInput& input) {
    return database_.insertSchedule(input, UtcTime::toDbText(clock_.utcNow()), kMaxSchedules);
}
Result<Schedule> ScheduleService::update(int64_t scheduleId, const ScheduleInput& input) {
    return database_.updateSchedule(scheduleId, input, UtcTime::toDbText(clock_.utcNow()));
}
Status ScheduleService::remove(int64_t scheduleId) {
    return database_.deleteSchedule(scheduleId);
}

void ScheduleService::runDue() {
    const auto schedules = database_.loadSchedules();
    if (!schedules.ok()) return; // 원인은 DB 쪽이 로그로 남긴다
    const auto now = clock_.utcNow();
    std::vector<std::pair<ScheduleOccurrence, Schedule>> due;
    for (const auto& schedule : *schedules.value) {
        if (auto occurrence = ScheduleRules::dueOccurrence(schedule, now)) due.emplace_back(std::move(*occurrence), schedule);
    }
    // 밀린 예약 여러 개를 한꺼번에 처리해도 나중 시각의 명령이 마지막에 남게 한다
    std::stable_sort(due.begin(), due.end(), [](const auto& a, const auto& b) { return a.first.utcText < b.first.utcText; });
    for (const auto& [occurrence, schedule] : due) {
        if (isStopping()) return;
        execute(schedule, occurrence);
    }
}

void ScheduleService::execute(const Schedule& schedule, const ScheduleOccurrence& occurrence) {
    // 실행 전에 "처리함"을 저장한다. 도중에 서버가 꺼져도 두 번 실행하지 않는다.
    // 목록을 읽은 뒤 사용자가 고치거나 지운 예약은 여기서 걸러진다
    if (!database_.claimScheduleRun(schedule.scheduleId, occurrence)) return;

    std::string result;
    try {
        const DeviceCommand command = schedule.input.turnOn ? DeviceCommand::turnOn() : DeviceCommand::turnOff();
        // 사람이 확인하지 않는 실행이므로 강제로 끄지 않는다
        const CommandResult outcome = devices_.executeCommand(schedule.input.deviceId, command, /*force=*/false);
        switch (outcome.outcome) {
            case CommandOutcome::Succeeded: result = "SUCCEEDED"; break;
            case CommandOutcome::Accepted:  result = "ACCEPTED"; break;
            case CommandOutcome::Failed:    result = ErrorMapping::describe(outcome.error.code).code; break;
        }
    } catch (const std::exception& e) {
        std::cerr << "[ScheduleService] 예약 실행 예외 (" << RequestValidation::sanitizeForLog(e.what()) << ")" << std::endl;
        result = ErrorMapping::describe(ErrorCode::Internal).code;
    }
    database_.saveScheduleResult(schedule.scheduleId, occurrence, result);
    std::cout << "[ScheduleService] 예약 " << schedule.scheduleId << " 실행: " << RequestValidation::sanitizeForLog(schedule.input.deviceId)
              << " " << (schedule.input.turnOn ? "ON" : "OFF") << " → " << result << std::endl;
}
