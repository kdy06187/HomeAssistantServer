#pragma once
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include "Clock.hpp"
#include "CopyOutcome.hpp"

class DatabaseManager;

// DB와 등록 정보를 <root>/<UTC 시각>/ 폴더에 하루 한 번 백업한다. 스레드는 없고 PeriodicTasks가 매분 부른다.
// 마지막 백업의 시각을 폴더 이름에서 읽으므로, 서버를 자주 껐다 켜도 하루 한 번이 지켜진다
class BackupService {
public:
    using RegistrationCopier = std::function<CopyOutcome(const std::filesystem::path& destination)>;
    enum class Outcome { NotDue, Completed, Deferred, Failed };

    static constexpr std::chrono::hours kInterval{24};
    static constexpr std::chrono::hours kRetryAfterFailure{1}; // 디스크가 꽉 찼을 때 매분 다시 시도하지 않게
    static constexpr std::size_t kBackupsToKeep = 14;

    BackupService(DatabaseManager& database, RegistrationCopier copyRegistration, const Clock& clock,
                  std::filesystem::path root);

    // 한 스레드에서만 부른다
    Outcome runIfDue();

private:
    std::optional<std::chrono::system_clock::time_point> latestBackupTime() const;
    Outcome createBackup();
    void pruneOldBackups(const std::string& newestName) const;

    DatabaseManager& database_;
    RegistrationCopier copyRegistration_;
    const Clock& clock_;
    const std::filesystem::path root_;
    std::optional<std::chrono::steady_clock::time_point> lastFailureAt_;
};
