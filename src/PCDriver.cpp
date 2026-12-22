#include "PCDriver.hpp"
#include "IMessageSender.hpp"
#include "DriverManager.hpp"
#include "Device.hpp"
#include <iostream>
#include <thread>
#include <chrono>

PCDriver::PCDriver(IMessageSender* sender) : pc_messenger_(sender) {}

DriverResult PCDriver::handleCommand(const Device& device, const DeviceCommand& command, bool force){
    std::cout << "[PCDriver] 명령 수신: " << toLogText(command) << " (Device ID: " << device.id << ")\n";
    // OFF 명령일 때만 가로채서 특수 시퀀스 실행
    if (command.onOffTarget() == false) {
        if (device.state == "OFFLINE" || device.state == "OFF") { 
            std::cout << "[PCDriver] 이미 꺼져있으므로 명령을 무시합니다.\n";
            return { false, 0 }; // 0초 대기
        }
        std::cout << "[PCDriver] PC 끄기 시퀀스 시작 (Device ID: " << device.id << ")\n";
        if (pc_messenger_) {
            std::string payload = R"({
                "action": "SYSTEM",
                "target": "OS",
                "value": "SHUTDOWN"
            })";
    
            if (!pc_messenger_->sendToPcAgent(payload).ok()) {
                // 켜져 있는 PC의 전원을 끊으면 데이터가 손상될 수 있다
                if (!force) {
                    std::cerr << "[PCDriver] PC가 종료 신호를 받지 못해 전원을 끄지 않습니다 (Device ID: " << device.id << ")" << std::endl;
                    return { false, 0, ErrorCode::PcAgentUnavailable };
                }
                std::cerr << "[PCDriver] PC가 종료 신호를 받지 못했지만 강제 요청이라 45초 뒤 전원을 끕니다 (Device ID: " << device.id << ")" << std::endl;
            }
        }   

        return { true, 45 };

    }

    return { true, 0 };
}
