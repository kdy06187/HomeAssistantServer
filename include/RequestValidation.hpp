#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include "Device.hpp"
#include "DeviceCommand.hpp"
#include "DriverType.hpp"
#include "Result.hpp"
#include "Schedule.hpp"
#include "../src/httplib.h"
#include "../src/json.hpp"

// 외부에서 들어온 값을 검사하는 순수 함수 모음. 예외를 던지지 않고 Result로 돌려준다.

struct CommissionInput {
    ProtocolType protocolType = ProtocolType::UNKNOWN;
    std::string deviceName;
    std::string payload;
    std::string ssid;
    std::string password;
    std::vector<DriverType> driverTypes;
};

struct CivilDate {
    int year = 0;
    int month = 0;
    int day = 0;
};

enum class HistoryPeriod { Day, Week, Month };

struct HistoryQuery {
    std::optional<CivilDate> from;
    std::optional<CivilDate> to;
    std::optional<HistoryPeriod> period;
    int64_t limit = 50;
};

namespace RequestValidation {
    constexpr size_t kMaxDeviceNameChars = 64;
    constexpr size_t kMaxSsidBytes = 32;
    constexpr size_t kMaxPasswordBytes = 63;
    constexpr int64_t kDefaultHistoryLimit = 50;
    constexpr int64_t kMaxHistoryLimit = 1000;
    constexpr int kMaxHistoryRangeDays = 366;
    constexpr int kMinHistoryYear = 2000;
    constexpr int kMaxHistoryYear = 2100;
    constexpr size_t kMaxBodyDeviceIdBytes = 64;
    constexpr size_t kMaxDriverTypes = 3;          // 드라이버 종류 수(1~3), 중복 불가
    constexpr size_t kMaxMatterPayloadBytes = 256; // "MT:" 포함

    // [A-Za-z0-9_-]{1,64}
    bool isValidDeviceId(const std::string& deviceId);

    // E2·E4 본문의 deviceId: 1~64바이트만 본다. 문자 종류는 검사하지 않는다 —
    // 1차 ID ARD_<IP>(점 포함)를 전환일에 E4로 지워야 하기 때문이다
    bool isValidBodyDeviceId(const std::string& deviceId);

    // 점으로 구분한 IPv4 문자열(예 192.168.0.5)인지
    bool isValidIpv4Address(const std::string& text);

    // 사설(10/8·172.16/12·192.168/16)·링크 로컬(169.254/16) IPv4인지. 루프백·공인·0.0.0.0 등은 false
    bool isLanIpv4Address(const std::string& text);

    // 등록 작업 ID 경로 형식 [a-z0-9-]{1,32}
    bool isValidJobId(const std::string& jobId);

    // HAC_HTTP_BIND·HAC_TCP_BIND 같은 바인딩 주소 환경 변수 값을 해석한다.
    // 없거나 빈 문자열이면 기본 0.0.0.0, IPv4 형식이 아니면 InvalidRequest
    Result<std::string> parseBindAddress(const char* environmentValue);

    // 제어문자를 ?로 바꾸고 maxLength 바이트로 자른다(UTF-8 글자 중간은 자르지 않음)
    std::string sanitizeForLog(const std::string& text, size_t maxLength = 200);

    // E2 명령 문자열을 값 객체로 바꾼다. "ON"/"OFF"만 통과(대소문자 구분), 그 밖은 nullopt
    std::optional<DeviceCommand> parseControlCommand(const std::string& text);

    // 수동 설정 코드(숫자 11 또는 21자리) 또는 QR 내용("MT:" + 0-9 A-Z . -)
    bool isValidMatterPayload(const std::string& payload);
    // 빈 값(서버 주소로 대체됨) 또는 IPv4
    bool isValidTcpPayload(const std::string& payload);

    Result<CommissionInput> parseCommission(const nlohmann::json& body);
    // 다섯 필드가 모두 필요하다. 요일은 하나 이상, 중복 불가
    Result<ScheduleInput> parseSchedule(const nlohmann::json& body);
    // 1 이상의 정수. 아니면 nullopt
    std::optional<int64_t> parseScheduleId(const std::string& text);
    Result<HistoryQuery> parseHistoryQuery(const httplib::Params& params);
}
