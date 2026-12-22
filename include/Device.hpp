#pragma once
#include <chrono>
#include <optional>
#include <string>
#include <vector>
#include <memory>
#include "IDeviceDriver.hpp"
#include "DriverType.hpp"
#include "ProtocolType.hpp"
class IDeviceDriver;

// 순수 데이터 보관용 기기 구조체
struct Device {
    std::string id;
    std::string name;
    ProtocolType protocol_type;
    std::string state;
    // TCP_DIY 기기의 마지막 접속 IP(표시용). 모르면 빈 문자열, Matter는 항상 빈 문자열
    std::string ip;
    // OFFLINE으로 바뀐 시각. 메모리에만 두고 DeviceManager::updateDeviceState만 바꾼다
    std::optional<std::chrono::system_clock::time_point> offlineSince;

    // 🌟 핵심: 기기에 부착된 특수 드라이버들을 담아두는 배열
    // (이 드라이버들을 꺼내서 실행하는 역할은 DriverManager가 담당합니다)
    std::vector<std::shared_ptr<IDeviceDriver>> attached_drivers;
    std::vector<DriverType> driver_types;
    // 기본 생성자
    Device() : protocol_type(ProtocolType::UNKNOWN), state("OFF") {}

    // 값 초기화용 생성자
    Device(std::string id, std::string name, ProtocolType type)
        : id(std::move(id)), name(std::move(name)), protocol_type(type), state("OFF") {}
};