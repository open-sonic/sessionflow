#include "library/database.hpp"

#include <sqlite3.h>

#include <utility>

namespace sessionflow
{

namespace
{

// How long a call waits for another connection's lock before it fails.
constexpr int s_busyTimeoutMilliseconds = 5000;

std::optional<sqlite3*> openConnection(const char* utf8Path)
{
    sqlite3* connection = nullptr;
    if (sqlite3_open_v2(utf8Path, &connection, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK)
    {
        sqlite3_close_v2(connection);
        return std::nullopt;
    }
    sqlite3_busy_timeout(connection, s_busyTimeoutMilliseconds);
    return connection;
}

} // namespace

std::optional<Database> Database::open(const std::filesystem::path& path)
{
    const std::u8string utf8 = path.u8string();
    const std::optional<sqlite3*> connection = openConnection(reinterpret_cast<const char*>(utf8.c_str()));
    if (!connection)
    {
        return std::nullopt;
    }
    return Database(*connection);
}

std::optional<Database> Database::openInMemory()
{
    const std::optional<sqlite3*> connection = openConnection(":memory:");
    if (!connection)
    {
        return std::nullopt;
    }
    return Database(*connection);
}

Database::Database(sqlite3* connection) noexcept : m_connection(connection)
{
}

Database::Database(Database&& other) noexcept
    : m_connection(std::exchange(other.m_connection, nullptr)), m_lastError(std::move(other.m_lastError))
{
}

Database& Database::operator=(Database&& other) noexcept
{
    if (this != &other)
    {
        sqlite3_close_v2(m_connection);
        m_connection = std::exchange(other.m_connection, nullptr);
        m_lastError = std::move(other.m_lastError);
    }
    return *this;
}

// close_v2 waits for statements that are still alive, close would leak the connection.
Database::~Database()
{
    sqlite3_close_v2(m_connection);
}

bool Database::execute(std::string_view sql)
{
    const std::string statement(sql);
    char* message = nullptr;
    if (sqlite3_exec(m_connection, statement.c_str(), nullptr, nullptr, &message) != SQLITE_OK)
    {
        m_lastError = message != nullptr ? message : "unknown error";
        sqlite3_free(message);
        return false;
    }
    m_lastError.clear();
    return true;
}

std::optional<std::int64_t> Database::queryInteger(std::string_view sql)
{
    sqlite3_stmt* statement = nullptr;
    if (sqlite3_prepare_v2(m_connection, sql.data(), static_cast<int>(sql.size()), &statement, nullptr) != SQLITE_OK)
    {
        captureError();
        return std::nullopt;
    }

    std::optional<std::int64_t> result;
    const int step = sqlite3_step(statement);
    if (step == SQLITE_ROW)
    {
        result = sqlite3_column_int64(statement, 0);
    }
    if (step == SQLITE_ROW || step == SQLITE_DONE)
    {
        m_lastError.clear();
    }
    else
    {
        captureError();
    }
    sqlite3_finalize(statement);
    return result;
}

std::optional<Statement> Database::prepare(std::string_view sql)
{
    sqlite3_stmt* statement = nullptr;
    if (sqlite3_prepare_v2(m_connection, sql.data(), static_cast<int>(sql.size()), &statement, nullptr) != SQLITE_OK)
    {
        captureError();
        return std::nullopt;
    }
    m_lastError.clear();
    return Statement(statement);
}

void Database::captureError()
{
    m_lastError = sqlite3_errmsg(m_connection);
}

Transaction::Transaction(Database& database) : m_database(database), m_open(database.execute("BEGIN IMMEDIATE"))
{
}

Transaction::~Transaction()
{
    // Not through execute(), so lastError() keeps the reason for the rollback. SQLite has
    // already rolled back by itself after some errors.
    if (m_open && sqlite3_get_autocommit(m_database.m_connection) == 0)
    {
        sqlite3_exec(m_database.m_connection, "ROLLBACK", nullptr, nullptr, nullptr);
    }
}

bool Transaction::commit()
{
    if (!m_open || !m_database.execute("COMMIT"))
    {
        return false;
    }
    m_open = false;
    return true;
}

Statement::Statement(sqlite3_stmt* statement) noexcept : m_statement(statement)
{
}

Statement::Statement(Statement&& other) noexcept : m_statement(std::exchange(other.m_statement, nullptr))
{
}

Statement& Statement::operator=(Statement&& other) noexcept
{
    if (this != &other)
    {
        sqlite3_finalize(m_statement);
        m_statement = std::exchange(other.m_statement, nullptr);
    }
    return *this;
}

Statement::~Statement()
{
    sqlite3_finalize(m_statement);
}

// SQLite numbers parameters from 1 and columns from 0. Both count from 0 here.
bool Statement::bind(int index, std::int64_t value)
{
    return sqlite3_bind_int64(m_statement, index + 1, value) == SQLITE_OK;
}

bool Statement::bind(int index, double value)
{
    return sqlite3_bind_double(m_statement, index + 1, value) == SQLITE_OK;
}

bool Statement::bind(int index, std::string_view value)
{
    return sqlite3_bind_text64(m_statement, index + 1, value.data(), value.size(), SQLITE_TRANSIENT, SQLITE_UTF8) ==
           SQLITE_OK;
}

bool Statement::bindNull(int index)
{
    return sqlite3_bind_null(m_statement, index + 1) == SQLITE_OK;
}

Statement::StepResult Statement::step()
{
    switch (sqlite3_step(m_statement))
    {
    case SQLITE_ROW:
        return StepResult::Row;
    case SQLITE_DONE:
        return StepResult::Done;
    default:
        return StepResult::Error;
    }
}

void Statement::reset()
{
    sqlite3_reset(m_statement);
    sqlite3_clear_bindings(m_statement);
}

bool Statement::isNull(int column) const
{
    return sqlite3_column_type(m_statement, column) == SQLITE_NULL;
}

std::int64_t Statement::integer(int column) const
{
    return sqlite3_column_int64(m_statement, column);
}

double Statement::real(int column) const
{
    return sqlite3_column_double(m_statement, column);
}

std::string Statement::text(int column) const
{
    const auto* data = reinterpret_cast<const char*>(sqlite3_column_text(m_statement, column));
    return data != nullptr ? std::string(data, static_cast<std::size_t>(sqlite3_column_bytes(m_statement, column)))
                           : std::string();
}

} // namespace sessionflow
