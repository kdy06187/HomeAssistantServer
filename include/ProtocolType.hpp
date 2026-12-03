#pragma once
#include <optional>
#include <string_view>

// DB에 정수로 저장된다. 번호를 명시해 순서를 바꿔도 값이 변하지 않게 하고, 새 값은 맨 뒤 번호로 붙인다
enum class ProtocolType {
    MATTER = 0,
    TCP_DIY = 1,
    UNKNOWN = 2,
};

struct ProtocolName {
    ProtocolType type;
    std::string_view name; // API(E1·E3 protocolType)에 쓰는 문자열
};

// 프로토콜 식별 표: 이름과 번호의 유일한 출처. UNKNOWN은 요청으로 받을 수 없는 값이라 넣지 않는다
inline constexpr ProtocolName kProtocolNames[] = {
    {ProtocolType::MATTER, "MATTER"},
    {ProtocolType::TCP_DIY, "TCP_DIY"},
};

std::string_view protocolNameOf(ProtocolType type);                   // 표에 없으면 "UNKNOWN"
std::optional<ProtocolType> parseProtocolName(std::string_view text); // 표에 없으면 nullopt
