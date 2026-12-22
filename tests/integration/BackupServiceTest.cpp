#include <gtest/gtest.h>
#include "BackupService.hpp"
#include "DatabaseManager.hpp"
#include "UtcTime.hpp"
#include "fakes/FakeClock.hpp"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

mode_t modeOf(const fs::path& path) {
    struct stat info {};
    return ::stat(path.c_str(), &info) == 0 ? (info.st_mode & 0777) : 0;
}

// 실제 파일 DB와 임시 폴더로 백업 전체를 돌린다. 등록 정보 복사만 가짜다
class BackupServiceTest : public ::testing::Test {
protected:
    void SetUp() override {
        dir_ = fs::temp_directory_path() /
               (std::string("hac_backup_test_") + std::to_string(::getpid()) + "_" +
                ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(dir_);
        fs::create_directories(dir_);
        root_ = dir_ / "backup";
        ASSERT_TRUE(database.init((dir_ / "source.db").string()));
        ASSERT_TRUE(database.insertDevice(Device("D_1", "lamp", ProtocolType::TCP_DIY)));
    }
    void TearDown() override {
        database.close();
        fs::remove_all(dir_);
    }

    BackupService makeService() {
        return BackupService(database, [this](const fs::path& destination) {
            ++copyCalls;
            if (copyThrows) throw std::runtime_error("copy failed");
            if (copyOutcome == CopyOutcome::Copied) std::ofstream(destination / "registered_devices.txt") << "SN-1,101\n";
            return copyOutcome;
        }, clock, root_);
    }
    std::set<std::string> entries() const {
        std::set<std::string> names;
        if (fs::exists(root_)) {
            for (const auto& entry : fs::directory_iterator(root_)) names.insert(entry.path().filename().string());
        }
        return names;
    }

    fs::path dir_;
    fs::path root_;
    DatabaseManager database;
    FakeClock clock{std::chrono::steady_clock::time_point{}, *UtcTime::fromDbText("2026-12-22 09:30:00")};
    CopyOutcome copyOutcome = CopyOutcome::Copied;
    bool copyThrows = false;
    int copyCalls = 0;
};

using Outcome = BackupService::Outcome;

TEST_F(BackupServiceTest, FirstRunCreatesRestorableOwnerOnlyBackup) {
    auto service = makeService();
    ASSERT_EQ(service.runIfDue(), Outcome::Completed);

    ASSERT_EQ(entries(), std::set<std::string>{"20261222T093000Z"});
    const fs::path backup = root_ / "20261222T093000Z";
    EXPECT_EQ(modeOf(root_), 0700u);
    EXPECT_EQ(modeOf(backup), 0700u);
    EXPECT_EQ(modeOf(backup / "home_assistant.db"), 0600u);
    EXPECT_TRUE(fs::exists(backup / "registered_devices.txt"));

    DatabaseManager restored;
    ASSERT_TRUE(restored.init((backup / "home_assistant.db").string()));
    const auto devices = restored.loadActiveDevices();
    ASSERT_EQ(devices.size(), 1u);
    EXPECT_EQ(devices[0].id, "D_1");
}

// 간격은 켜진 시간이 아니라 마지막 백업 시각으로 잰다: 서버를 다시 켜도(새 객체) 이어진다
TEST_F(BackupServiceTest, RunsOncePerDayAcrossRestarts) {
    EXPECT_EQ(makeService().runIfDue(), Outcome::Completed);
    clock.advance(24h - 1s);
    EXPECT_EQ(makeService().runIfDue(), Outcome::NotDue);
    clock.advance(1s);
    EXPECT_EQ(makeService().runIfDue(), Outcome::Completed);
    EXPECT_EQ(entries(), (std::set<std::string>{"20261222T093000Z", "20261223T093000Z"}));
}

TEST_F(BackupServiceTest, KeepsNewestBackupsAndNeverTouchesOtherFolders) {
    fs::create_directories(root_ / "my-notes");
    auto service = makeService();
    for (std::size_t day = 0; day < BackupService::kBackupsToKeep + 2; ++day) {
        ASSERT_EQ(service.runIfDue(), Outcome::Completed);
        clock.advance(24h);
    }
    const auto names = entries();
    EXPECT_EQ(names.size(), BackupService::kBackupsToKeep + 1); // 백업 14개 + my-notes
    EXPECT_EQ(names.count("my-notes"), 1u);
    EXPECT_EQ(names.count("20261222T093000Z"), 0u);
    EXPECT_EQ(names.count("20261223T093000Z"), 0u);
    EXPECT_EQ(names.count("20261224T093000Z"), 1u);
}

// chip-tool이 도는 중이면 흔적 없이 미루고 다음 주기에 바로 다시 시도한다
TEST_F(BackupServiceTest, BusyRegistrationDefersWithoutLeftovers) {
    auto service = makeService();
    copyOutcome = CopyOutcome::Busy;
    EXPECT_EQ(service.runIfDue(), Outcome::Deferred);
    EXPECT_TRUE(entries().empty());

    copyOutcome = CopyOutcome::Copied;
    clock.advance(1min);
    EXPECT_EQ(service.runIfDue(), Outcome::Completed);
}

TEST_F(BackupServiceTest, FailureLeavesNothingAndRetriesAfterAnHour) {
    auto service = makeService();
    copyOutcome = CopyOutcome::Failed;
    EXPECT_EQ(service.runIfDue(), Outcome::Failed);
    EXPECT_TRUE(entries().empty());

    copyOutcome = CopyOutcome::Copied;
    clock.advance(59min);
    EXPECT_EQ(service.runIfDue(), Outcome::NotDue);
    EXPECT_EQ(copyCalls, 1);
    clock.advance(1min);
    EXPECT_EQ(service.runIfDue(), Outcome::Completed);
}

TEST_F(BackupServiceTest, CopierExceptionAndClosedDatabaseFailCleanly) {
    copyThrows = true;
    EXPECT_EQ(makeService().runIfDue(), Outcome::Failed);
    EXPECT_TRUE(entries().empty());

    copyThrows = false;
    database.close();
    EXPECT_EQ(makeService().runIfDue(), Outcome::Failed);
    EXPECT_TRUE(entries().empty());
}

// 시계가 앞서 있던 때의 백업이 있어도 백업이 멈추지 않고, 방금 만든 것이 정리 대상이 되지 않는다
TEST_F(BackupServiceTest, FutureBackupsNeitherBlockNorEvictNewOne) {
    for (int day = 10; day < 10 + static_cast<int>(BackupService::kBackupsToKeep); ++day) {
        fs::create_directories(root_ / ("203001" + std::to_string(day) + "T000000Z"));
    }
    EXPECT_EQ(makeService().runIfDue(), Outcome::Completed);
    EXPECT_EQ(entries().count("20261222T093000Z"), 1u);
    EXPECT_EQ(entries().size(), BackupService::kBackupsToKeep);
}

TEST_F(BackupServiceTest, LeftoverTemporaryFolderIsRemoved) {
    fs::create_directories(root_ / ".tmp-20261220T000000Z");
    EXPECT_EQ(makeService().runIfDue(), Outcome::Completed);
    EXPECT_EQ(entries(), std::set<std::string>{"20261222T093000Z"});
}

TEST_F(BackupServiceTest, SnapshotNeverOverwritesExistingFile) {
    const fs::path existing = dir_ / "existing.db";
    std::ofstream(existing) << "keep me";
    EXPECT_FALSE(database.snapshotTo(existing.string()));
    std::ifstream in(existing);
    std::string text;
    std::getline(in, text);
    EXPECT_EQ(text, "keep me");
}

}  // namespace
