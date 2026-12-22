#pragma once
#include "IDeviceDriver.hpp"
#include "ProtocolDriver.hpp" // 기존 통신 추상화 클래스 활용
#include <memory>
#include <string>
class IMessageSender;
class PCDriver : public IDeviceDriver {
private:
    IMessageSender* pc_messenger_;
public:
    PCDriver(IMessageSender* pc_messenger);
    // OnTurnOff 대신 단일 진입점 사용: 
    // 드라이버가 명령을 가로챘다면 true, 관여하지 않는다면 false를 반환.
    // 끄기는 PC가 종료 신호를 받았을 때만 진행한다. force면 받지 못해도 진행한다
    DriverResult handleCommand(const Device& device, const DeviceCommand& command, bool force) override;
};