#include <gtest/gtest.h>
#include "DeviceCommand.hpp"
#include "RequestValidation.hpp"
#include "TcpProtocol.hpp"

TEST(DeviceCommandTest, ParseControlCommandAcceptsOnlyOnAndOff) {
    EXPECT_EQ(RequestValidation::parseControlCommand("ON"), DeviceCommand::turnOn());
    EXPECT_EQ(RequestValidation::parseControlCommand("OFF"), DeviceCommand::turnOff());
    for (const char* bad : {"on", "Off", "", "TURN_ON", " ON", "ON\n"}) {
        EXPECT_FALSE(RequestValidation::parseControlCommand(bad).has_value()) << bad;
    }
}

TEST(DeviceCommandTest, EqualityAndTargetAndLogText) {
    EXPECT_EQ(DeviceCommand::turnOff(), DeviceCommand::turnOff());
    EXPECT_NE(DeviceCommand::turnOn(), DeviceCommand::turnOff());
    EXPECT_EQ(DeviceCommand::turnOn().onOffTarget(), std::optional<bool>(true));
    EXPECT_EQ(DeviceCommand::turnOff().onOffTarget(), std::optional<bool>(false));
    EXPECT_EQ(toLogText(DeviceCommand::turnOn()), "ON");
    EXPECT_EQ(toLogText(DeviceCommand::turnOff()), "OFF");
}

// 펌웨어가 해석하는 바이트이므로 한 글자도 바뀌면 안 된다
TEST(DeviceCommandTest, TcpRelayBytesAreFixed) {
    const auto on = TcpProtocol::relayValueFor(DeviceCommand::turnOn());
    const auto off = TcpProtocol::relayValueFor(DeviceCommand::turnOff());
    ASSERT_TRUE(on && off);
    nlohmann::json request;
    ASSERT_TRUE(TcpProtocol::buildCommandRequest(*on, request));
    EXPECT_EQ(TcpProtocol::toLine(request), "{\"action\":\"CONTROL\",\"target\":\"RELAY\",\"value\":\"ON\"}\n");
    ASSERT_TRUE(TcpProtocol::buildCommandRequest(*off, request));
    EXPECT_EQ(TcpProtocol::toLine(request), "{\"action\":\"CONTROL\",\"target\":\"RELAY\",\"value\":\"OFF\"}\n");
}
