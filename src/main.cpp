#include <iostream>
#include <chrono>
#include <sqlite3.h>
#include "DeviceManager.hpp"
#include "DatabaseManager.hpp"
#include "TCPDriver.hpp"
#include "MacResolver.hpp"
#include "MatterController.hpp"
#include "ProcessChipToolRunner.hpp"
#include "CommissioningService.hpp"
#include <unordered_map>
#include "HTTPServer.hpp"
#include "RequestValidation.hpp"
#include "DriverManager.hpp"
#include "PCDriver.hpp"
#include "TcpMessageSender.hpp"
#include "ApiAuth.hpp"
#include "BackupService.hpp"
#include "PeriodicTasks.hpp"
#include "ScheduleService.hpp"
#include "Clock.hpp"
#include "DelayedCommandScheduler.hpp"
#include <csignal>
#include <cstdlib>
#include <unistd.h>
#include <sys/stat.h>  // umask
namespace {
// 소멸 시 TCP 수락 스레드를 멈춘다. 수락 스레드가 접속 알림으로 DeviceManager를 부르므로,
// manager보다 늦게 선언해(먼저 소멸) 조기 return에서도 소멸한 manager를 부르지 않게 한다
struct TcpServerStopGuard {
    explicit TcpServerStopGuard(TCPDriver& target) : driver(target) {}
    ~TcpServerStopGuard() { driver.stopServer(); }
    TcpServerStopGuard(const TcpServerStopGuard&) = delete;
    TcpServerStopGuard& operator=(const TcpServerStopGuard&) = delete;
    TCPDriver& driver;
};
// 소멸 시 스케줄러를 멈춘다(이미 멈췄으면 아무 일도 하지 않음)
struct SchedulerStopGuard {
    explicit SchedulerStopGuard(DelayedCommandScheduler& target) : scheduler(target) {}
    ~SchedulerStopGuard() { scheduler.stopAndCancelAll(); }
    SchedulerStopGuard(const SchedulerStopGuard&) = delete;
    SchedulerStopGuard& operator=(const SchedulerStopGuard&) = delete;
    DelayedCommandScheduler& scheduler;
};
}  // namespace

int main() {
    // 어떤 스레드보다 먼저 막아야 이후 만드는 모든 스레드(와 chip-tool 자식 준비 단계)가 마스크를 물려받아,
    // 종료 신호가 main의 sigwait 한 곳으로만 모인다
    sigset_t terminationSignals;
    sigemptyset(&terminationSignals);
    sigaddset(&terminationSignals, SIGTERM);
    sigaddset(&terminationSignals, SIGINT);
    pthread_sigmask(SIG_BLOCK, &terminationSignals, nullptr);

    // 서버와 자식 chip-tool이 만드는 파일(DB·등록 파일·/tmp의 chip-tool 저장소)을 소유자만 읽게 한다
    umask(077);
    signal(SIGPIPE, SIG_IGN);
    std::cout << "=== 🏠 홈 어시스턴트 코어 부팅 ===" << std::endl;

    // 기기 드라이버를 띄우기 전에 확인해, 토큰이 없으면 아무것도 시작하지 않는다.
    const auto apiToken = ApiAuth::loadToken("../config/api_token");
    if (!apiToken) {
        std::cerr << "❌ API 토큰 로드 실패! 서버를 시작하지 않습니다." << std::endl;
        return 1;
    }

    // 잘못된 주소로 조용히 기본값(모든 NIC)에 열리지 않도록, 형식 오류는 시작 실패로 처리한다.
    // 로그에는 변수 이름만 남긴다.
    const auto httpBindAddress = RequestValidation::parseBindAddress(std::getenv("HAC_HTTP_BIND"));
    if (!httpBindAddress.ok()) {
        std::cerr << "❌ 환경 변수 HAC_HTTP_BIND 형식 오류(IPv4 주소 필요). 서버를 시작하지 않습니다." << std::endl;
        return 1;
    }

    // HTTP와 같은 방식으로 TCP 바인딩 주소를 읽는다(기기 접속 포트 8080)
    const auto tcpBindAddress = RequestValidation::parseBindAddress(std::getenv("HAC_TCP_BIND"));
    if (!tcpBindAddress.ok()) {
        std::cerr << "❌ 환경 변수 HAC_TCP_BIND 형식 오류(IPv4 주소 필요). 서버를 시작하지 않습니다." << std::endl;
        return 1;
    }

    // PC 종료 메시지를 받을 에이전트의 MAC. 형식 오류면 조용히 "모든 연결에 보냄"으로 돌지 않고 시작하지 않는다
    const auto pcAgentId = TcpAgentConfig::parsePcAgentId(std::getenv("HAC_PC_AGENT_MAC"));
    if (!pcAgentId.ok()) {
        std::cerr << "❌ 환경 변수 HAC_PC_AGENT_MAC 형식 오류(MAC 주소 필요). 서버를 시작하지 않습니다." << std::endl;
        return 1;
    }
    if (*pcAgentId.value) {
        std::cout << "[Main] PC 에이전트 ID: " << **pcAgentId.value << std::endl;
    } else {
        std::cerr << "[TCPDriver] HAC_PC_AGENT_MAC 미설정 — PC 종료 메시지를 모든 연결에 보냄" << std::endl;
    }

    // 0. 데이터베이스 준비
    DatabaseManager database;
    if (!database.init("../db/home_assistant.db")) {
        std::cerr << "❌ DB 초기화 실패!" << std::endl;
        return 1;
    }
    std::cout << "✅ 데이터베이스 로드 완료!" << std::endl;
    // 1. 조립. 선언의 역순으로 소멸하므로 "쓰는 쪽"을 나중에 선언한다:
    //    httpServer → commissioning(취소·join) → schedules → periodicTasks → 스케줄러 가드 → TCP 정지 가드 → manager → scheduler → 드라이버·러너 → clock → database 순으로 소멸
    DriverManager deviceDrivers;
    SystemClock clock;
    ProcNetArpResolver macResolver;  // 접속 IP → MAC(기기 ID)
    TCPDriver tcpDriver(macResolver, *pcAgentId.value);
    ProcessChipToolRunner chipToolRunner;  // chip-tool을 셸 없이 실행한다
    MatterController matterController(chipToolRunner, parseSetupPin, clock);
    DelayedCommandScheduler scheduler(clock);
    DeviceManager manager(database, deviceDrivers, scheduler, clock);
    // 예외·조기 return으로 나가도 만기 작업이 해제된 드라이버를 쓰기 전에 스케줄러 스레드를 멈춘다
    // 소멸은 선언의 역순: 스케줄러 가드가 먼저(지연 명령 정지) → TCP 가드(수락 정지). 정상 종료 순서와 같다
    TcpServerStopGuard tcpServerStopGuard(tcpDriver);
    SchedulerStopGuard schedulerStopGuard(scheduler);
    BackupService backup(database, [&matterController](const std::filesystem::path& destination) {
        return matterController.copyRegistrationTo(destination);
    }, clock, "../backup");
    PeriodicTasks periodicTasks(manager, &backup);
    ScheduleService schedules(database, manager, clock);

    // 접속한 TCP 기기의 IP를 목록(E1)·DB에 반영한다. 수락 스레드가 맵 락 없이 부른다
    tcpDriver.setConnectionListener([&manager](const TcpConnectionInfo& info) {
        manager.onTcpConnected(info.deviceId, info.ip);
    });

    // 2. 드라이버 등록. DeviceManager와 CommissioningService가 같은 맵을 쓰게 한 곳에서 정한다
    // (한쪽에만 등록하면 커미셔닝 확정 훅이 조용히 빠진다)
    const std::unordered_map<ProtocolType, ProtocolDriver*> protocolDrivers{
        {ProtocolType::TCP_DIY, &tcpDriver}, {ProtocolType::MATTER, &matterController}};
    // chip-tool 저장소(fabric 키)를 소유자 전용 폴더로 만들지 못하면 DB·토큰·포트 실패처럼 시작하지 않는다
    if (!matterController.Initialize()) {
        std::cerr << "❌ chip-tool 저장소 준비 실패. 서버를 시작하지 않습니다." << std::endl;
        return 1;
    }
    std::cout << "[Main] MatterController 초기화 및 스레드 구동 성공!" << std::endl;
    // 어떤 프로토콜의 기기든 PC 종료 메시지는 TCP 드라이버(에이전트 연결)로 보낸다
    deviceDrivers.registerDriver(DriverType::PC_DRIVER, [&tcpDriver]() {
        return std::make_shared<PCDriver>(&tcpDriver);
    });
    for (const auto& [type, driver] : protocolDrivers) manager.registerDriver(type, driver);
    manager.initFromDatabase();

    // 3. 포트 8080으로 TCP 서버 시작. 기기를 메모리에 올린 뒤에 열어야 접속 알림의 ip가 로드 값에 덮이지 않는다
    // (initFromDatabase는 TCP 연결을 쓰지 않는다). 포트를 못 열면 반쯤 켜진 채 돌지 않고 바로 끝낸다
    if (!tcpDriver.startServer(8080, *tcpBindAddress.value)) {
        std::cerr << "❌ TCP 포트 8080을 열 수 없습니다(원인은 위 [TCPDriver] 로그). 서버를 종료합니다." << std::endl;
        return 1;
    }

    // 커미셔닝 작업 스레드가 드라이버·manager를 쓰므로 그 뒤에, 이 서비스를 쓰는 httpServer보다 앞에 선언한다.
    // 소멸자가 stop(취소 + join)을 부르므로 조기 return·예외에도 작업 스레드가 남지 않는다
    CommissioningService commissioning(manager, protocolDrivers, clock);
    HTTPServer httpServer(manager, commissioning, *apiToken, 8000, *httpBindAddress.value, &schedules);
    // start()가 바인딩까지 마치므로 실패하면 바로 알 수 있다. 수락 스레드가 listen에 들어갈 때까지 한 번 더 확인한다
    if (!httpServer.start() || !httpServer.waitUntilReady(std::chrono::seconds(5))) {
        std::cerr << "❌ HTTP 포트 8000을 열 수 없습니다(원인은 위 [HTTPServer] 로그). 서버를 종료합니다." << std::endl;
        return 1;
    }
    // 시작이 모두 성공한 뒤에 만기 작업·주기 점검 스레드를 켠다
    scheduler.start();
    periodicTasks.start();
    schedules.start();
    commissioning.start();

    //  관리 대상 기기 임시 등록
    // manager.addDevice("Arduino_1", "거실 전등", ProtocolType::TCP_DIY);
    // manager.addDevice("1", "스마트 플러그", ProtocolType::MATTER);

    // 종료 신호가 올 때까지 대기한다
    int signalNumber = 0;
    const int waitError = sigwait(&terminationSignals, &signalNumber);
    if (waitError != 0) {
        // 대기 자체가 실패해도 종료 절차는 그대로 진행한다
        std::cerr << "[Main] sigwait 실패(오류 " << waitError << "), 종료를 진행합니다" << std::endl;
    }
    // 종료가 늦어질 때 한 번 더 보내면 기본 동작으로 즉시 끝나도록, main 스레드만 마스크를 푼다
    pthread_sigmask(SIG_UNBLOCK, &terminationSignals, nullptr);
    std::cout << "[Main] 종료 신호 수신(" << (signalNumber == SIGTERM ? "SIGTERM" : signalNumber == SIGINT ? "SIGINT" : "없음")
              << "), 종료를 시작합니다" << std::endl;

    // 0단계: 진행 중인 chip-tool을 끊고, 대기 중인 지연 명령을 취소한다.
    // 이 단계가 HTTP 정지보다 먼저여야 종료 중에 45초가 만기되어 PC 전원이 꺼지는 일이 없다
    manager.beginShutdown();
    commissioning.requestCancel();  // TCP 접속 대기·BLE 스캔이 1초 안에 멈추도록 HTTP 정지보다 먼저 알린다
    chipToolRunner.cancelAll();
    schedules.stop();  // 지연 명령을 취소한 뒤 예약이 새 지연 명령을 만들지 않게 먼저 멈춘다
    scheduler.stopAndCancelAll();
    periodicTasks.stop();
    httpServer.stop();
    commissioning.stop();  // 진행 중 작업이 Cancelled로 끝날 때까지 join
    matterController.shutdown();
    tcpDriver.stopServer();
    database.close();
    std::cout << "[Main] 종료 완료" << std::endl;
    return 0;
}
