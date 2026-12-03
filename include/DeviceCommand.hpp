#pragma once
#include <optional>
#include <ostream>
#include <string>
#include <variant>

// 기기 기능 묶음. Matter 클러스터 단위와 맞춘다
enum class DeviceCapability { OnOff };
// 기능에 하는 일
enum class CommandAction { Set };
// 명령 값. 지금 쓰는 형만 둔다. 새 형은 그 기능을 넣을 때 추가한다
using CommandValue = std::variant<bool>;

// 값 객체: 불변이고 같음 비교는 필드 값으로 한다
struct DeviceCommand {
    DeviceCapability capability;
    CommandAction action;
    CommandValue value;

    static DeviceCommand turnOn() { return {DeviceCapability::OnOff, CommandAction::Set, true}; }
    static DeviceCommand turnOff() { return {DeviceCapability::OnOff, CommandAction::Set, false}; }

    // 켜고 끄기 명령이면 목표값(true=켜기), 아니면 nullopt
    std::optional<bool> onOffTarget() const {
        if (capability != DeviceCapability::OnOff || action != CommandAction::Set) return std::nullopt;
        if (const bool* target = std::get_if<bool>(&value)) return *target;
        return std::nullopt;
    }

    friend bool operator==(const DeviceCommand& a, const DeviceCommand& b) {
        return a.capability == b.capability && a.action == b.action && a.value == b.value;
    }
    friend bool operator!=(const DeviceCommand& a, const DeviceCommand& b) { return !(a == b); }
};

// 로그용 짧은 이름. 켜기/끄기는 기존 로그와 같게 "ON"/"OFF"
inline std::string toLogText(const DeviceCommand& command) {
    if (const auto target = command.onOffTarget()) return *target ? "ON" : "OFF";
    return "UNKNOWN_COMMAND";
}

// gtest 실패 메시지도 이 출력을 쓴다
inline std::ostream& operator<<(std::ostream& out, const DeviceCommand& command) {
    return out << toLogText(command);
}
