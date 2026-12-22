#include "RequestValidation.hpp"
#include <algorithm>
#include "EnergyAggregation.hpp"
#include <arpa/inet.h>
#include <cerrno>
#include <cstdlib>

namespace {

bool isControlChar(unsigned char c) {
    return c < 0x20 || c == 0x7f;
}

bool hasControlChar(const std::string& text) {
    for (unsigned char c : text) {
        if (isControlChar(c)) return true;
    }
    return false;
}

bool isUtf8Continuation(unsigned char c) {
    return (c & 0xC0) == 0x80;
}

// 엄격한 UTF-8 검사: 연속 바이트 단독, 잘린 시퀀스, overlong, 서로게이트, U+10FFFF 초과를 거부한다
bool isValidUtf8(const std::string& text) {
    size_t i = 0;
    while (i < text.size()) {
        const unsigned char lead = text[i];
        size_t extra = 0;
        unsigned char secondMin = 0x80, secondMax = 0xBF;
        if (lead < 0x80) {
            ++i;
            continue;
        } else if (lead >= 0xC2 && lead <= 0xDF) {
            extra = 1;
        } else if (lead >= 0xE0 && lead <= 0xEF) {
            extra = 2;
            if (lead == 0xE0) secondMin = 0xA0;  // overlong 방지
            if (lead == 0xED) secondMax = 0x9F;  // 서로게이트 방지
        } else if (lead >= 0xF0 && lead <= 0xF4) {
            extra = 3;
            if (lead == 0xF0) secondMin = 0x90;
            if (lead == 0xF4) secondMax = 0x8F;  // U+10FFFF 초과 방지
        } else {
            return false;  // 연속 바이트가 맨 앞에 옴, C0·C1, F5 이상
        }
        if (i + extra >= text.size()) return false;  // 시퀀스가 잘림
        const unsigned char second = text[i + 1];
        if (second < secondMin || second > secondMax) return false;
        for (size_t k = 2; k <= extra; ++k) {
            if (!isUtf8Continuation(text[i + k])) return false;
        }
        i += extra + 1;
    }
    return true;
}

// UTF-8 글자 수(연속 바이트를 세지 않는다)
size_t countUtf8Chars(const std::string& text) {
    size_t count = 0;
    for (unsigned char c : text) {
        if (!isUtf8Continuation(c)) ++count;
    }
    return count;
}

Result<CommissionInput> invalidCommission(const std::string& reason) {
    return Result<CommissionInput>::failure(ErrorCode::InvalidRequest, reason);
}

Result<HistoryQuery> invalidHistory(const std::string& reason) {
    return Result<HistoryQuery>::failure(ErrorCode::InvalidRequest, reason);
}

bool isAllDigits(const std::string& text) {
    if (text.empty()) return false;
    for (unsigned char c : text) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}


// 문자열 필드를 읽는다. 없으면 absent, 문자열이 아니면 wrongType.
enum class FieldState { ok, absent, wrongType };

FieldState readString(const nlohmann::json& body, const char* key, std::string& out) {
    const auto it = body.find(key);
    if (it == body.end()) return FieldState::absent;
    if (!it->is_string()) return FieldState::wrongType;
    out = it->get<std::string>();
    return FieldState::ok;
}

// driverTypes 원소는 1~3만, 최대 3개, 중복 없이 허용한다(0은 보내지 않는 값).
// 상한이 없으면 [1,1,1,…] 한 요청으로 PC 드라이버가 수천 개 붙어 OFF 한 번이 종료 메시지를 수천 번 보낸다
bool parseDriverTypes(const nlohmann::json& value, std::vector<DriverType>& out) {
    if (!value.is_array() || value.size() > RequestValidation::kMaxDriverTypes) return false;
    for (const auto& item : value) {
        if (!item.is_number_integer()) return false;
        const auto number = item.get<int64_t>();
        if (number < 1 || number > 3) return false;
        const auto type = static_cast<DriverType>(number);
        if (std::find(out.begin(), out.end(), type) != out.end()) return false;
        out.push_back(type);
    }
    return true;
}

bool isLeapYear(int year) {
    return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

int daysInMonth(int year, int month) {
    static const int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return (month == 2 && isLeapYear(year)) ? 29 : kDays[month - 1];
}

// 정확히 YYYY-MM-DD이고 달력에 있는 날짜만 허용한다
std::optional<CivilDate> parseDate(const std::string& text) {
    if (text.size() != 10 || text[4] != '-' || text[7] != '-') return std::nullopt;
    for (size_t i = 0; i < text.size(); ++i) {
        if (i == 4 || i == 7) continue;
        if (text[i] < '0' || text[i] > '9') return std::nullopt;
    }
    CivilDate date;
    date.year = std::stoi(text.substr(0, 4));
    date.month = std::stoi(text.substr(5, 2));
    date.day = std::stoi(text.substr(8, 2));
    // 먼 날짜는 시각 변환에서 오버플로하므로 연도 범위를 제한한다
    if (date.year < RequestValidation::kMinHistoryYear || date.year > RequestValidation::kMaxHistoryYear || date.month < 1 || date.month > 12) return std::nullopt;
    if (date.day < 1 || date.day > daysInMonth(date.year, date.month)) return std::nullopt;
    return date;
}

std::optional<HistoryPeriod> parsePeriod(const std::string& text) {
    if (text == "day") return HistoryPeriod::Day;
    if (text == "week") return HistoryPeriod::Week;
    if (text == "month") return HistoryPeriod::Month;
    return std::nullopt;
}

// 부호 없는 10진수만. 64비트 범위를 넘으면 실패
std::optional<int64_t> parseLimitNumber(const std::string& text) {
    if (!isAllDigits(text)) return std::nullopt;
    errno = 0;
    const long long value = std::strtoll(text.c_str(), nullptr, 10);
    if (errno == ERANGE) return std::nullopt;
    return static_cast<int64_t>(value);
}

}  // namespace

bool RequestValidation::isValidBodyDeviceId(const std::string& deviceId) {
    return !deviceId.empty() && deviceId.size() <= kMaxBodyDeviceIdBytes;
}

bool RequestValidation::isValidDeviceId(const std::string& deviceId) {
    if (deviceId.empty() || deviceId.size() > 64) return false;
    for (unsigned char c : deviceId) {
        const bool allowed = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                             c == '_' || c == '-';
        if (!allowed) return false;
    }
    return true;
}

bool RequestValidation::isValidIpv4Address(const std::string& text) {
    // inet_pton은 C 문자열이라 중간 NUL 뒤를 무시한다
    if (text.find('\0') != std::string::npos) return false;
    in_addr address{};
    return inet_pton(AF_INET, text.c_str(), &address) == 1;
}

bool RequestValidation::isLanIpv4Address(const std::string& text) {
    if (text.find('\0') != std::string::npos) return false;
    in_addr address{};
    if (inet_pton(AF_INET, text.c_str(), &address) != 1) return false;
    const uint32_t host = ntohl(address.s_addr);
    return (host >> 24) == 10 || (host >> 20) == ((172u << 4) | 1u) || (host >> 16) == ((192u << 8) | 168u) ||
           (host >> 16) == ((169u << 8) | 254u);
}

std::optional<DeviceCommand> RequestValidation::parseControlCommand(const std::string& text) {
    if (text == "ON") return DeviceCommand::turnOn();
    if (text == "OFF") return DeviceCommand::turnOff();
    return std::nullopt;
}

bool RequestValidation::isValidJobId(const std::string& jobId) {
    if (jobId.empty() || jobId.size() > 32) return false;
    return std::all_of(jobId.begin(), jobId.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
    });
}

Result<std::string> RequestValidation::parseBindAddress(const char* environmentValue) {
    if (environmentValue == nullptr || environmentValue[0] == '\0') {
        return Result<std::string>::success("0.0.0.0");
    }
    const std::string address(environmentValue);
    if (!isValidIpv4Address(address)) {
        return Result<std::string>::failure(ErrorCode::InvalidRequest, "IPv4 형식이 아님");
    }
    return Result<std::string>::success(address);
}

std::string RequestValidation::sanitizeForLog(const std::string& text, size_t maxLength) {
    size_t length = text.size() > maxLength ? maxLength : text.size();
    // 글자 중간에서 잘리면 그 글자를 통째로 버린다
    while (length > 0 && length < text.size() && isUtf8Continuation(static_cast<unsigned char>(text[length]))) {
        --length;
    }
    std::string result = text.substr(0, length);
    for (char& c : result) {
        if (isControlChar(static_cast<unsigned char>(c))) c = '?';
    }
    return result;
}

// 수동 설정 코드(숫자 11 또는 21자리) 또는 QR 내용("MT:" + 0-9 A-Z . -)
bool RequestValidation::isValidMatterPayload(const std::string& payload) {
    if (isAllDigits(payload)) return payload.size() == 11 || payload.size() == 21;
    if (payload.rfind("MT:", 0) != 0 || payload.size() == 3) return false;
    if (payload.size() > RequestValidation::kMaxMatterPayloadBytes) return false;
    for (size_t i = 3; i < payload.size(); ++i) {
        const char c = payload[i];
        const bool allowed = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || c == '.' || c == '-';
        if (!allowed) return false;
    }
    return true;
}

bool RequestValidation::isValidTcpPayload(const std::string& payload) {
    return payload.empty() || RequestValidation::isValidIpv4Address(payload);
}

Result<CommissionInput> RequestValidation::parseCommission(const nlohmann::json& body) {
    if (!body.is_object()) return invalidCommission("본문이 객체가 아님");

    std::string protocolText;
    if (readString(body, "protocolType", protocolText) != FieldState::ok) return invalidCommission("protocolType");
    const auto protocolType = parseProtocolName(protocolText);
    if (!protocolType) return invalidCommission("protocolType 값");

    CommissionInput input;
    input.protocolType = *protocolType;

    if (readString(body, "deviceName", input.deviceName) != FieldState::ok) return invalidCommission("deviceName");
    if (!isValidUtf8(input.deviceName)) return invalidCommission("deviceName UTF-8");
    const size_t nameChars = countUtf8Chars(input.deviceName);
    if (nameChars < 1 || nameChars > kMaxDeviceNameChars) return invalidCommission("deviceName 길이");

    if (readString(body, "payload", input.payload) != FieldState::ok) return invalidCommission("payload");
    if (hasControlChar(input.payload)) return invalidCommission("payload 제어문자");
    // payload 형식은 프로토콜마다 달라 드라이버(isValidCommissionPayload)가 접수 때 판단한다

    // 선택 필드: 빠지면 빈 문자열, 있는데 문자열이 아니면 오류
    if (readString(body, "ssid", input.ssid) == FieldState::wrongType) return invalidCommission("ssid");
    if (readString(body, "password", input.password) == FieldState::wrongType) return invalidCommission("password");
    if (input.ssid.size() > kMaxSsidBytes) return invalidCommission("ssid 길이");
    if (input.password.size() > kMaxPasswordBytes) return invalidCommission("password 길이");

    if (hasControlChar(input.deviceName) || hasControlChar(input.ssid) || hasControlChar(input.password)) {
        return invalidCommission("제어문자");
    }
    if (!isValidUtf8(input.deviceName) || !isValidUtf8(input.ssid) || !isValidUtf8(input.password)) {
        return invalidCommission("UTF-8");
    }

    const auto typesIt = body.find("driverTypes");
    if (typesIt != body.end() && !parseDriverTypes(*typesIt, input.driverTypes)) {
        return invalidCommission("driverTypes");
    }
    return Result<CommissionInput>::success(std::move(input));
}

Result<HistoryQuery> RequestValidation::parseHistoryQuery(const httplib::Params& params) {
    HistoryQuery query;
    query.limit = kDefaultHistoryLimit;

    const auto find = [&params](const char* key) -> const std::string* {
        const auto it = params.find(key);
        return it == params.end() ? nullptr : &it->second;
    };

    for (const char* key : {"from", "to", "period", "limit"}) {
        if (params.count(key) > 1) return invalidHistory("중복 파라미터");
    }

    if (const std::string* text = find("from")) {
        query.from = parseDate(*text);
        if (!query.from) return invalidHistory("from 형식");
    }
    if (const std::string* text = find("to")) {
        query.to = parseDate(*text);
        if (!query.to) return invalidHistory("to 형식");
    }
    if (const std::string* text = find("period")) {
        query.period = parsePeriod(*text);
        if (!query.period) return invalidHistory("period 값");
    }
    if (const std::string* text = find("limit")) {
        const auto limit = parseLimitNumber(*text);
        if (!limit || *limit < 1) return invalidHistory("limit 값");
        query.limit = *limit > kMaxHistoryLimit ? kMaxHistoryLimit : *limit;
    }

    if (query.period && (!query.from || !query.to)) return invalidHistory("period에는 from·to 필요");
    if (query.from && query.to) {
        const int64_t days = EnergyAggregation::daysFromCivil(*query.to) - EnergyAggregation::daysFromCivil(*query.from);
        if (days < 0) return invalidHistory("from이 to보다 늦음");
        if (days + 1 > kMaxHistoryRangeDays) return invalidHistory("범위 366일 초과");
    }
    return Result<HistoryQuery>::success(std::move(query));
}

Result<ScheduleInput> RequestValidation::parseSchedule(const nlohmann::json& body) {
    const auto invalid = [](const char* reason) { return Result<ScheduleInput>::failure(ErrorCode::InvalidRequest, reason); };
    if (!body.is_object()) return invalid("객체 아님");
    for (const char* key : {"deviceId", "command", "time"}) {
        if (!body.contains(key) || !body[key].is_string()) return invalid("문자열 필드 누락");
    }
    if (!body.contains("days") || !body["days"].is_array() || body["days"].empty()) return invalid("days 형식");
    if (!body.contains("enabled") || !body["enabled"].is_boolean()) return invalid("enabled 형식");

    ScheduleInput input;
    input.deviceId = body["deviceId"].get<std::string>();
    if (!isValidBodyDeviceId(input.deviceId)) return invalid("deviceId 길이");
    const auto command = parseControlCommand(body["command"].get<std::string>());
    if (!command) return invalid("command 값");
    input.turnOn = *command == DeviceCommand::turnOn();
    const auto minuteOfDay = ScheduleRules::parseTime(body["time"].get<std::string>());
    if (!minuteOfDay) return invalid("time 형식");
    input.minuteOfDay = *minuteOfDay;
    for (const auto& day : body["days"]) {
        const auto bit = day.is_string() ? ScheduleRules::dayBit(day.get<std::string>()) : std::nullopt;
        if (!bit || (input.daysMask & *bit)) return invalid("days 값·중복");
        input.daysMask |= *bit;
    }
    input.enabled = body["enabled"].get<bool>();
    return Result<ScheduleInput>::success(std::move(input));
}

std::optional<int64_t> RequestValidation::parseScheduleId(const std::string& text) {
    if (text.empty() || text.size() > 18) return std::nullopt; // 18자리까지는 int64를 넘지 않는다
    int64_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return std::nullopt;
        value = value * 10 + (c - '0');
    }
    return value > 0 ? std::optional<int64_t>(value) : std::nullopt;
}
