#include "BackupService.hpp"
#include "DatabaseManager.hpp"
#include "UtcTime.hpp"
#include <algorithm>
#include <fcntl.h>
#include <iostream>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

namespace {
const std::string kTemporaryPrefix = ".tmp-";

// 폴더 이름 "20261222T093000Z". 사전순이 곧 시간순이다
std::string toBackupName(std::chrono::system_clock::time_point time) {
    const std::string text = UtcTime::toDbText(time); // YYYY-MM-DD HH:MM:SS
    return text.substr(0, 4) + text.substr(5, 2) + text.substr(8, 2) + "T" +
           text.substr(11, 2) + text.substr(14, 2) + text.substr(17, 2) + "Z";
}

// 백업 폴더 이름이 아니면 nullopt. 사용자가 둔 다른 폴더를 백업으로 오인해 지우지 않게 한다
std::optional<std::chrono::system_clock::time_point> parseBackupName(const std::string& name) {
    if (name.size() != 16 || name[8] != 'T' || name[15] != 'Z') return std::nullopt;
    return UtcTime::fromDbText(name.substr(0, 4) + "-" + name.substr(4, 2) + "-" + name.substr(6, 2) + " " +
                               name.substr(9, 2) + ":" + name.substr(11, 2) + ":" + name.substr(13, 2));
}

std::vector<std::string> listBackupNames(const fs::path& root) {
    std::vector<std::string> names;
    std::error_code ec;
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code typeError;
        const std::string name = it->path().filename().string();
        if (parseBackupName(name) && it->is_directory(typeError)) names.push_back(name);
    }
    std::sort(names.begin(), names.end());
    return names;
}

// 이름을 바꾸기 전에 내용을 디스크에 내려, 정전 뒤 "완성된 이름의 빈 백업"이 남지 않게 한다
bool flushToDisk(const fs::path& directory) {
    const int fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return false;
    const bool ok = ::syncfs(fd) == 0;
    ::close(fd);
    return ok;
}

// 끝까지 성공하지 못하면 만들던 폴더를 지운다(예외 포함)
struct TemporaryDirectory {
    explicit TemporaryDirectory(fs::path target) : path(std::move(target)) {}
    ~TemporaryDirectory() {
        std::error_code ec;
        if (!path.empty()) fs::remove_all(path, ec);
    }
    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;
    void release() { path.clear(); }
    fs::path path;
};
}  // namespace

BackupService::BackupService(DatabaseManager& database, RegistrationCopier copyRegistration, const Clock& clock,
                             fs::path root)
    : database_(database), copyRegistration_(std::move(copyRegistration)), clock_(clock), root_(std::move(root)) {}

std::optional<std::chrono::system_clock::time_point> BackupService::latestBackupTime() const {
    const auto now = clock_.utcNow();
    std::optional<std::chrono::system_clock::time_point> latest;
    for (const auto& name : listBackupNames(root_)) {
        const auto time = parseBackupName(name);
        // 시계가 앞서 있던 때 만든 "미래" 백업을 믿으면 그날까지 백업이 멈춘다
        if (*time <= now && (!latest || *time > *latest)) latest = time;
    }
    return latest;
}

BackupService::Outcome BackupService::runIfDue() {
    if (lastFailureAt_ && clock_.steadyNow() - *lastFailureAt_ < kRetryAfterFailure) return Outcome::NotDue;
    const auto latest = latestBackupTime();
    if (latest && clock_.utcNow() - *latest < kInterval) return Outcome::NotDue;

    Outcome outcome = Outcome::Failed;
    try {
        outcome = createBackup();
    } catch (const std::exception& e) {
        std::cerr << "[BackupService] 백업 중 예외: " << e.what() << std::endl;
    }
    if (outcome == Outcome::Failed) {
        lastFailureAt_ = clock_.steadyNow();
        std::cerr << "[BackupService] ❌ 자동 백업 실패, 1시간 뒤 다시 시도합니다" << std::endl;
    } else {
        lastFailureAt_.reset();
    }
    return outcome;
}

BackupService::Outcome BackupService::createBackup() {
    const auto startedAt = clock_.steadyNow();
    std::error_code ec;
    fs::create_directories(root_, ec);
    // DB와 기기 제어 키가 들어가므로 소유자만 들어올 수 있어야 한다
    if (ec || ::chmod(root_.c_str(), 0700) != 0) {
        std::cerr << "[BackupService] 백업 폴더 준비 실패" << std::endl;
        return Outcome::Failed;
    }
    // 백업 도중 서버가 꺼져 남은 임시 폴더를 치운다
    std::vector<fs::path> leftovers;
    for (fs::directory_iterator it(root_, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().filename().string().rfind(kTemporaryPrefix, 0) == 0) leftovers.push_back(it->path());
    }
    for (const auto& path : leftovers) fs::remove_all(path, ec);

    const std::string name = toBackupName(clock_.utcNow());
    TemporaryDirectory temporary(root_ / (kTemporaryPrefix + name));
    if (::mkdir(temporary.path.c_str(), 0700) != 0) {
        std::cerr << "[BackupService] 임시 폴더 생성 실패" << std::endl;
        return Outcome::Failed;
    }

    // 미뤄질 수 있는 쪽을 먼저 해 DB 복사를 헛되이 하지 않는다
    const CopyOutcome copied = copyRegistration_(temporary.path);
    if (copied == CopyOutcome::Busy) return Outcome::Deferred;
    if (copied == CopyOutcome::Failed) return Outcome::Failed;
    if (!database_.snapshotTo((temporary.path / "home_assistant.db").string())) return Outcome::Failed;
    if (!flushToDisk(temporary.path)) {
        std::cerr << "[BackupService] 디스크 기록 실패" << std::endl;
        return Outcome::Failed;
    }

    fs::rename(temporary.path, root_ / name, ec);
    if (ec) {
        std::cerr << "[BackupService] 백업 폴더 확정 실패: " << ec.message() << std::endl;
        return Outcome::Failed;
    }
    temporary.release();
    pruneOldBackups(name);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(clock_.steadyNow() - startedAt);
    std::cout << "[BackupService] 자동 백업 완료: " << name << " (" << elapsed.count() << "ms)" << std::endl;
    return Outcome::Completed;
}

// 시계가 뒤로 가서 이름이 가장 오래돼 보여도 방금 만든 백업은 지우지 않는다
void BackupService::pruneOldBackups(const std::string& newestName) const {
    std::vector<std::string> others = listBackupNames(root_);
    others.erase(std::remove(others.begin(), others.end(), newestName), others.end());
    for (std::size_t i = 0; i + (kBackupsToKeep - 1) < others.size(); ++i) {
        std::error_code ec;
        fs::remove_all(root_ / others[i], ec);
        if (ec) std::cerr << "[BackupService] 오래된 백업 삭제 실패: " << others[i] << std::endl;
    }
}
