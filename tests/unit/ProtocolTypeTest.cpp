#include <gtest/gtest.h>
#include <set>
#include <string>
#include "ProtocolType.hpp"

TEST(ProtocolTypeTest, NumbersStoredInDatabaseAreFixed) {
    EXPECT_EQ(static_cast<int>(ProtocolType::MATTER), 0);
    EXPECT_EQ(static_cast<int>(ProtocolType::TCP_DIY), 1);
    EXPECT_EQ(static_cast<int>(ProtocolType::UNKNOWN), 2);
}

TEST(ProtocolTypeTest, NameTableRoundTripsAndHasNoDuplicates) {
    std::set<std::string> names;
    std::set<ProtocolType> types;
    for (const auto& entry : kProtocolNames) {
        EXPECT_EQ(parseProtocolName(entry.name), entry.type);
        EXPECT_EQ(protocolNameOf(entry.type), entry.name);
        names.insert(std::string(entry.name));
        types.insert(entry.type);
    }
    EXPECT_EQ(names.size(), std::size(kProtocolNames));
    EXPECT_EQ(types.size(), std::size(kProtocolNames));
    EXPECT_EQ(protocolNameOf(ProtocolType::MATTER), "MATTER");
    EXPECT_EQ(protocolNameOf(ProtocolType::TCP_DIY), "TCP_DIY");
}

TEST(ProtocolTypeTest, UnknownAndWrongCaseAreRejected) {
    EXPECT_EQ(protocolNameOf(ProtocolType::UNKNOWN), "UNKNOWN");
    for (const char* bad : {"UNKNOWN", "matter", "Tcp_Diy", "", "MATTER "}) {
        EXPECT_FALSE(parseProtocolName(bad).has_value()) << bad;
    }
}
