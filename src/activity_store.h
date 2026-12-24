#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace cloudnav::activity {

// Values are stable database keys. All is the aggregate, never a stored operation.
enum class FileKind { All, Copied, Updated, Archived, Failed, Moved, Conflict, Skipped };
using FileCounts = std::array<size_t, static_cast<size_t>(FileKind::Skipped) + 1>;
struct FileDetail {
    std::string path;
    FileKind kind = FileKind::All;
    std::string action;
    std::uint64_t bytes = 0;
};

enum class FileSort { Default, File, Action, Size };
struct FileQuery {
    std::string account;
    std::uint64_t completed = 0;
    std::wstring search;
    FileKind filter = FileKind::All;
    FileSort sort = FileSort::Default;
    bool descending = false;
    size_t offset = 0, limit = 6;
};
struct FilePage {
    std::vector<FileDetail> rows;
    FileCounts counts{}; // Matching search, before filtering by action.
    size_t total = 0;    // Matching search and action, before paging.
    bool available = false;
};

FileCounts CountFiles(const std::vector<FileDetail>& rows) noexcept;
bool SaveFiles(const std::string& account, std::uint64_t completed, const std::vector<FileDetail>& rows,
               const std::filesystem::path& database = {}) noexcept;
std::map<std::uint64_t, FileCounts> ReadRunCounts(const std::string& account,
               const std::filesystem::path& database = {}) noexcept;
FileCounts ReadCounts(const std::string& account, std::uint64_t completed,
               const std::filesystem::path& database = {}) noexcept;
FilePage ReadFiles(const FileQuery& query, const std::filesystem::path& database = {}) noexcept;
// Exports every matching row in the selected order, independent of the visible page.
bool ExportFiles(const FileQuery& query, const std::filesystem::path& destination,
                 const std::filesystem::path& database = {}) noexcept;

} // namespace cloudnav::activity
