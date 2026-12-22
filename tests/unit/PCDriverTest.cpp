#include <gtest/gtest.h>
#include "PCDriver.hpp"
#include "Device.hpp"
#include "fakes/MockMessageSender.hpp"

using ::testing::_;
using ::testing::HasSubstr;
using ::testing::StrictMock;

namespace {
Device makeDeviceWithState(const std::string& state) {
    Device device("PC_1", "pc", ProtocolType::TCP_DIY);
    device.state = state;
    return device;
}

TEST(PCDriverHandleCommand, OffOnRunningDeviceSendsShutdownAndDelays45Seconds) {
    StrictMock<MockMessageSender> sender;
    EXPECT_CALL(sender, sendToPcAgent(HasSubstr("SHUTDOWN"))).Times(1);
    PCDriver driver(&sender);

    DriverResult result = driver.handleCommand(makeDeviceWithState("ON"), DeviceCommand::turnOff(), false);

    EXPECT_TRUE(result.proceed_hardware);
    EXPECT_EQ(result.delay_seconds, 45);
}

TEST(PCDriverHandleCommand, OffOnAlreadyOffDeviceSendsNothingAndBlocksHardware) {
    StrictMock<MockMessageSender> sender;
    PCDriver driver(&sender);

    for (const char* state : {"OFF", "OFFLINE"}) {
        DriverResult result = driver.handleCommand(makeDeviceWithState(state), DeviceCommand::turnOff(), false);
        EXPECT_FALSE(result.proceed_hardware) << state;
        EXPECT_EQ(result.delay_seconds, 0) << state;
        EXPECT_EQ(result.blockReason, ErrorCode::CommandBlocked) << state;
    }
}

// PC가 종료 신호를 받지 못하면 전원을 끊지 않는다. 사용자가 강제하면 끄되 45초는 그대로 기다린다
TEST(PCDriverHandleCommand, UndeliveredShutdownBlocksUnlessForced) {
    StrictMock<MockMessageSender> sender;
    EXPECT_CALL(sender, sendToPcAgent(HasSubstr("SHUTDOWN"))).Times(2)
        .WillRepeatedly(::testing::Return(Status::failure(ErrorCode::DeviceUnreachable, "no agent")));
    PCDriver driver(&sender);

    const DriverResult refused = driver.handleCommand(makeDeviceWithState("ON"), DeviceCommand::turnOff(), false);
    EXPECT_FALSE(refused.proceed_hardware);
    EXPECT_EQ(refused.delay_seconds, 0);
    EXPECT_EQ(refused.blockReason, ErrorCode::PcAgentUnavailable);

    const DriverResult forced = driver.handleCommand(makeDeviceWithState("ON"), DeviceCommand::turnOff(), true);
    EXPECT_TRUE(forced.proceed_hardware);
    EXPECT_EQ(forced.delay_seconds, 45);
}

TEST(PCDriverHandleCommand, OnCommandDoesNotInterfere) {
    StrictMock<MockMessageSender> sender;
    PCDriver driver(&sender);

    DriverResult result = driver.handleCommand(makeDeviceWithState("OFF"), DeviceCommand::turnOn(), false);

    EXPECT_TRUE(result.proceed_hardware);
    EXPECT_EQ(result.delay_seconds, 0);
}

TEST(PCDriverHandleCommand, OffOnUnknownStateSendsShutdown) {
    StrictMock<MockMessageSender> sender;
    EXPECT_CALL(sender, sendToPcAgent(_)).Times(1);
    PCDriver driver(&sender);

    DriverResult result = driver.handleCommand(makeDeviceWithState("UNKNOWN"), DeviceCommand::turnOff(), false);

    EXPECT_EQ(result.delay_seconds, 45);
}

TEST(PCDriverHandleCommand, OffWithoutSenderStillDelays) {
    PCDriver driver(nullptr);

    DriverResult result = driver.handleCommand(makeDeviceWithState("ON"), DeviceCommand::turnOff(), false);

    EXPECT_TRUE(result.proceed_hardware);
    EXPECT_EQ(result.delay_seconds, 45);
}
}  // namespace
