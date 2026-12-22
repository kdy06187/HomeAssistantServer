#pragma once
#include "Device.hpp"
#include "DeviceCommand.hpp"
#include "Result.hpp"
#include <string>
// 순환 참조(Circular Reference) 방지를 위한 전방 선언
class Device;

struct DriverResult {
    bool proceed_hardware; // 다음 단계(하드웨어 프로토콜 제어) 진행 여부
    int delay_seconds;     // 하드웨어 제어 전 대기할 시간 (초, 0이면 즉시 실행)
    ErrorCode blockReason = ErrorCode::CommandBlocked; // proceed_hardware가 false일 때 호출자에게 알릴 이유
};

class IDeviceDriver {
public:
    virtual ~IDeviceDriver() = default;

    // 디바이스 명령을 처리하는 가상 함수. force: 사용자가 위험을 확인하고 강제한 명령
    virtual DriverResult handleCommand(const Device& device, const DeviceCommand& command, bool force) = 0;
};