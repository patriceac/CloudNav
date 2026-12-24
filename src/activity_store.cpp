#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shlobj.h>
#include <winsqlite/winsqlite3.h>

#include "activity_store.h"
#include <algorithm>
#include <fstream>
#include <memory>
#include <string_view>

#pragma comment(lib, "winsqlite3.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace cloudnav::activity {
namespace {
using Path = std::filesystem::path;
using Connection = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;
static_assert(static_cast<int>(FileKind::Failed) == 4, "Keep the failure-first SQLite index in sync");

Path Location(const Path& database) {
    if (!database.empty()) return database;
    PWSTR local = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &local))) throw SQLITE_CANTOPEN;
    std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> folder(local, CoTaskMemFree);
    return Path(local) / L"CloudNav" / L"Migration" / L"activity.sqlite3";
}

void Check(int rc) {
    if (rc != SQLITE_OK) throw rc;
}

void Exec(sqlite3* db, const char* sql) {
    Check(sqlite3_exec(db, sql, nullptr, nullptr, nullptr));
}

Connection Open(const Path& path, bool write = false) {
    sqlite3* raw = nullptr;
    const auto rc = sqlite3_open_v2(path.u8string().c_str(), &raw,
        write ? SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE : SQLITE_OPEN_READONLY, nullptr);
    Connection db(raw, sqlite3_close);
    Check(rc);
    Check(sqlite3_busy_timeout(raw, write ? 5000 : 250));
    // Keep a consistent snapshot between counting and fetching a page. Closing rolls back on errors.
    Exec(raw, write ? "PRAGMA foreign_keys=ON; PRAGMA journal_mode=WAL; BEGIN IMMEDIATE" : "BEGIN");
    return db;
}

class Statement {
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt{nullptr, sqlite3_finalize};
public:
    Statement(sqlite3* db, const std::string& sql) {
        sqlite3_stmt* raw = nullptr;
        Check(sqlite3_prepare_v2(db, sql.c_str(), -1, &raw, nullptr));
        stmt.reset(raw);
    }
    void bind(int i, sqlite3_int64 n) { Check(sqlite3_bind_int64(stmt.get(), i, n)); }
    void bind(int i, const std::string& s) {
        Check(sqlite3_bind_text(stmt.get(), i, s.data(), static_cast<int>(s.size()), SQLITE_TRANSIENT));
    }
    bool next() {
        const auto rc = sqlite3_step(stmt.get());
        if (rc == SQLITE_ROW) return true;
        if (rc != SQLITE_DONE) throw rc;
        return false;
    }
    void execute() { next(); Check(sqlite3_reset(stmt.get())); }
    sqlite3_int64 number(int i) const { return sqlite3_column_int64(stmt.get(), i); }
    std::string text(int i) const {
        const auto* s = sqlite3_column_text(stmt.get(), i);
        if (!s) throw SQLITE_ERROR;
        return reinterpret_cast<const char*>(s);
    }
};

// SQLite's built-in NOCASE and lower() only fold ASCII.
std::string Fold(const std::wstring& text) {
    if (text.empty()) return {};
    std::wstring lower(text.size(), 0);
    const int size = static_cast<int>(text.size());
    const int n = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, text.data(), size,
                                lower.data(), size, nullptr, nullptr, 0);
    if (!n) throw SQLITE_ERROR;
    lower.resize(n);
    std::replace(lower.begin(), lower.end(), L'\\', L'/');
    return Path(lower).u8string();
}

sqlite3_int64 RunId(sqlite3* db, const FileQuery& q) {
    Statement find(db, "SELECT id FROM runs WHERE account=? AND completed=?");
    find.bind(1, q.account);
    find.bind(2, q.completed);
    if (!find.next()) throw SQLITE_NOTFOUND;
    return find.number(0);
}

void AddCount(FileCounts& counts, sqlite3_int64 kind, sqlite3_int64 n) {
    if (kind <= 0 || static_cast<size_t>(kind) >= counts.size() || n < 0) throw SQLITE_CORRUPT;
    counts[static_cast<size_t>(kind)] = static_cast<size_t>(n);
    counts[0] += static_cast<size_t>(n);
}

Statement Select(sqlite3* db, sqlite3_int64 run, const FileQuery& q, bool page) {
    std::string sql = "SELECT path,kind,action,bytes FROM files WHERE run=?1";
    if (!q.search.empty()) sql += " AND instr(folded,?2)>0";
    if (q.filter != FileKind::All) sql += " AND kind=?3";
    sql += " ORDER BY ";
    switch (q.sort) {
    case FileSort::File: sql += "name"; break;
    case FileSort::Action: sql += "action"; break;
    case FileSort::Size: sql += "bytes"; break;
    default: sql += "(kind=4)"; break; // Errors first, then original operation order.
    }
    sql += (q.sort == FileSort::Default || q.descending) ? " DESC" : " ASC";
    if (page) sql += " LIMIT ?4 OFFSET ?5";
    Statement rows(db, sql);
    rows.bind(1, run);
    if (!q.search.empty()) rows.bind(2, Fold(q.search));
    if (q.filter != FileKind::All) rows.bind(3, static_cast<int>(q.filter));
    if (page) {
        rows.bind(4, q.limit);
        rows.bind(5, q.offset);
    }
    return rows;
}

void CsvText(std::ostream& out, const std::string& value) {
    out << '"';
    // Cloud filenames are untrusted spreadsheet input.
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first != std::string::npos && std::string_view("=+-@").find(value[first]) != std::string_view::npos)
        out << '\'';
    for (char c : value) {
        if (c == '"') out << '"';
        out << c;
    }
    out << '"';
}
} // namespace

FileCounts CountFiles(const std::vector<FileDetail>& rows) noexcept {
    FileCounts counts{};
    for (const auto& row : rows) {
        const auto kind = static_cast<size_t>(row.kind);
        if (kind && kind < counts.size()) { ++counts[0]; ++counts[kind]; }
    }
    return counts;
}

bool SaveFiles(const std::string& account, std::uint64_t completed, const std::vector<FileDetail>& rows,
               const Path& database) noexcept {
    if (account.empty() || !completed) return false;
    try {
        auto db = Open(Location(database), true);
        Exec(db.get(), R"(
            CREATE TABLE IF NOT EXISTS runs(id INTEGER PRIMARY KEY,account TEXT NOT NULL,completed INTEGER NOT NULL,
                UNIQUE(account,completed));
            CREATE TABLE IF NOT EXISTS totals(run INTEGER REFERENCES runs ON DELETE CASCADE,
                kind INTEGER,n INTEGER,PRIMARY KEY(run,kind)) WITHOUT ROWID;
            CREATE TABLE IF NOT EXISTS files(run INTEGER REFERENCES runs ON DELETE CASCADE,
                path TEXT,kind INTEGER,action TEXT,bytes INTEGER,name TEXT,folded TEXT);
            CREATE INDEX IF NOT EXISTS by_default ON files(run,(kind=4) DESC);
            CREATE INDEX IF NOT EXISTS by_name ON files(run,name);
            CREATE INDEX IF NOT EXISTS by_action ON files(run,action);
            CREATE INDEX IF NOT EXISTS by_size ON files(run,bytes);
        )");
        Statement insert(db.get(), "INSERT OR REPLACE INTO runs(account,completed) VALUES(?,?)");
        insert.bind(1, account);
        insert.bind(2, completed);
        insert.execute();
        const auto run = sqlite3_last_insert_rowid(db.get());
        Statement file(db.get(), "INSERT INTO files VALUES(?,?,?,?,?,?,?)");
        file.bind(1, run);
        for (const auto& row : rows) {
            const auto folded = Fold(std::filesystem::u8path(row.path).native());
            file.bind(2, row.path);
            file.bind(3, static_cast<int>(row.kind));
            file.bind(4, row.action);
            file.bind(5, row.bytes);
            file.bind(6, folded.substr(folded.find_last_of('/') + 1));
            file.bind(7, folded);
            file.execute();
        }
        const auto counts = CountFiles(rows);
        if (counts[0] != rows.size()) return false;
        Statement tally(db.get(), "INSERT INTO totals VALUES(?,?,?)");
        tally.bind(1, run);
        for (size_t i = 1; i < counts.size(); ++i) if (counts[i]) {
            tally.bind(2, i);
            tally.bind(3, counts[i]);
            tally.execute();
        }
        Exec(db.get(), "DELETE FROM runs WHERE id IN (SELECT id FROM runs ORDER BY completed DESC LIMIT -1 OFFSET 64); COMMIT");
        return true;
    } catch (...) { return false; }
}

std::map<std::uint64_t, FileCounts> ReadRunCounts(const std::string& account, const Path& database) noexcept {
    try {
        auto db = Open(Location(database));
        Statement totals(db.get(), "SELECT completed,kind,n FROM runs LEFT JOIN totals ON run=id WHERE account=?");
        totals.bind(1, account);
        std::map<std::uint64_t, FileCounts> result;
        while (totals.next()) {
            auto& counts = result[totals.number(0)];
            if (totals.number(1)) AddCount(counts, totals.number(1), totals.number(2));
        }
        return result;
    } catch (...) { return {}; }
}

FileCounts ReadCounts(const std::string& account, std::uint64_t completed, const Path& database) noexcept {
    const auto runs = ReadRunCounts(account, database);
    const auto item = runs.find(completed);
    return item != runs.end() ? item->second : FileCounts{};
}

FilePage ReadFiles(const FileQuery& q, const Path& database) noexcept {
    try {
        auto db = Open(Location(database));
        const auto run = RunId(db.get(), q);
        FilePage page;
        Statement totals(db.get(), q.search.empty() ? "SELECT kind,n FROM totals WHERE run=?" :
            "SELECT kind,count(*) FROM files WHERE run=? AND instr(folded,?)>0 GROUP BY kind");
        totals.bind(1, run);
        if (!q.search.empty()) totals.bind(2, Fold(q.search));
        while (totals.next()) AddCount(page.counts, totals.number(0), totals.number(1));
        page.total = page.counts.at(static_cast<size_t>(q.filter));
        auto rows = Select(db.get(), run, q, true);
        while (rows.next()) {
            const auto kind = rows.number(1);
            if (kind <= 0 || static_cast<size_t>(kind) >= page.counts.size()) return {};
            page.rows.push_back({rows.text(0), static_cast<FileKind>(kind), rows.text(2),
                                 static_cast<std::uint64_t>(rows.number(3))});
        }
        page.available = true;
        return page;
    } catch (...) { return {}; }
}

bool ExportFiles(const FileQuery& q, const Path& destination, const Path& database) noexcept {
    try {
        const auto path = Location(database);
        auto db = Open(path);
        auto rows = Select(db.get(), RunId(db.get(), q), q, false);
        if (std::filesystem::exists(destination) && std::filesystem::equivalent(path, destination)) return false;
        std::ofstream out(destination, std::ios::binary);
        out.exceptions(std::ios::failbit | std::ios::badbit);
        out << "\xEF\xBB\xBF" "File,Action,Bytes\r\n";
        while (rows.next()) {
            CsvText(out, rows.text(0));
            out << ',';
            CsvText(out, rows.text(2));
            out << ',' << rows.number(3) << "\r\n";
        }
        out.close();
        return true;
    } catch (...) { return false; }
}

} // namespace cloudnav::activity
