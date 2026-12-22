#pragma once
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "Clock.hpp"
#include "Result.hpp"
#include "Schedule.hpp"

class DatabaseManager;
class DeviceManager;

// 요일·시각 예약을 관리하고, 스레드 하나가 매분 만기된 예약을 실행한다.
// 예약은 DB에만 두므로 스레드와 HTTP 요청이 함께 써도 된다. mutex_는 스레드 시작·정지 표시만 보호한다
class ScheduleService {
public:
    static constexpr int kMaxSchedules = 50;
    // 서버를 켠 직후에는 TCP 기기가 다시 접속하기 전이라 첫 확인을 늦춘다
    static constexpr std::chrono::seconds kStartupDelay{30};

    // devices·database·clock은 이 객체보다 오래 살아야 한다
    ScheduleService(DatabaseManager& database, DeviceManager& devices, const Clock& clock);
    ~ScheduleService();
    ScheduleService(const ScheduleService&) = delete;
    ScheduleService& operator=(const ScheduleService&) = delete;

    void start();
    // 실행 중인 예약 하나가 끝날 때까지 기다린다. 남은 예약은 시작하지 않는다
    void stop();

    Result<std::vector<Schedule>> list();
    // 없는·숨긴 기기 DeviceNotFound, 개수 초과 ScheduleLimit
    Result<Schedule> create(const ScheduleInput& input);
    // 내용 전체를 바꾼다. 고친 시각보다 앞선 시점은 실행하지 않는다. 없는 예약 ScheduleNotFound
    Result<Schedule> update(int64_t scheduleId, const ScheduleInput& input);
    Status remove(int64_t scheduleId);

    // 지금 만기인 예약을 시각순으로 실행한다. 스레드가 부르며, 시험에서 직접 부를 수 있다
    void runDue();

private:
    void run();
    bool isStopping();
    void execute(const Schedule& schedule, const ScheduleOccurrence& occurrence);

    DatabaseManager& database_;
    DeviceManager& devices_;
    const Clock& clock_;
    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable wakeUp_;
    bool isRunning_ = false;
    bool stopRequested_ = false;
};
