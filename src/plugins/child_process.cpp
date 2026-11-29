#include "plugins/child_process.hpp"

#include <system_error>

#if defined(_WIN32)
#include <cstddef>
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;
#endif

namespace sessionflow
{

namespace
{

#if defined(_WIN32)

std::system_error lastError()
{
    return {static_cast<int>(GetLastError()), std::system_category(), "start process"};
}

// Follows the rules of CommandLineToArgvW: backslashes are literal unless a quote follows, then
// they are escapes and have to be doubled.
std::wstring quoted(const std::wstring& argument)
{
    std::wstring result = L"\"";
    std::size_t backslashes = 0;
    for (const wchar_t character : argument)
    {
        if (character == L'\\')
        {
            ++backslashes;
            continue;
        }
        result.append(character == L'"' ? 2 * backslashes + 1 : backslashes, L'\\');
        backslashes = 0;
        result += character;
    }
    result.append(2 * backslashes, L'\\');
    result += L'"';
    return result;
}

// Holds every child. The system ends them when the last handle to the job closes, which happens
// when this process ends, even by a crash. So the handle is never closed here.
HANDLE childJob()
{
    static const HANDLE s_job = []
    {
        const HANDLE job = CreateJobObjectW(nullptr, nullptr);
        if (job == nullptr)
        {
            throw lastError();
        }
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
        {
            const std::system_error error = lastError();
            CloseHandle(job);
            throw error;
        }
        return job;
    }();
    return s_job;
}

// Puts a process into the job at its start, so there is no moment where it could outlive us.
class JobAttribute
{
  public:
    JobAttribute() : m_job(childJob())
    {
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        m_storage.resize(size);
        if (!InitializeProcThreadAttributeList(list(), 1, 0, &size))
        {
            throw lastError();
        }
        if (!UpdateProcThreadAttribute(list(), 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &m_job, sizeof(m_job), nullptr,
                                       nullptr))
        {
            const std::system_error error = lastError();
            DeleteProcThreadAttributeList(list());
            throw error;
        }
    }

    ~JobAttribute()
    {
        DeleteProcThreadAttributeList(list());
    }

    JobAttribute(const JobAttribute&) = delete;
    JobAttribute& operator=(const JobAttribute&) = delete;

    LPPROC_THREAD_ATTRIBUTE_LIST list() noexcept
    {
        return reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(m_storage.data());
    }

  private:
    HANDLE m_job;
    std::vector<std::byte> m_storage;
};

#else

void checkSpawn(int error)
{
    if (error != 0)
    {
        throw std::system_error(error, std::generic_category(), "start process");
    }
}

// Closes every file except the standard streams in the child. Plugin code must not reach files
// the engine happens to have open.
class SpawnOptions
{
  public:
    SpawnOptions()
    {
        checkSpawn(posix_spawn_file_actions_init(&m_actions));
        const int error = posix_spawnattr_init(&m_attributes);
        if (error != 0)
        {
            posix_spawn_file_actions_destroy(&m_actions);
            checkSpawn(error);
        }
    }

    ~SpawnOptions()
    {
        posix_spawnattr_destroy(&m_attributes);
        posix_spawn_file_actions_destroy(&m_actions);
    }

    SpawnOptions(const SpawnOptions&) = delete;
    SpawnOptions& operator=(const SpawnOptions&) = delete;

    void closeFiles()
    {
#if defined(__APPLE__)
        checkSpawn(posix_spawnattr_setflags(&m_attributes, POSIX_SPAWN_CLOEXEC_DEFAULT));
        for (int fd = STDIN_FILENO; fd <= STDERR_FILENO; ++fd)
        {
            if (fcntl(fd, F_GETFD) != -1)
            {
                checkSpawn(posix_spawn_file_actions_addinherit_np(&m_actions, fd));
            }
        }
#elif defined(__GLIBC__)
// Older versions can't close a range here.
#if __GLIBC_PREREQ(2, 34)
        checkSpawn(posix_spawn_file_actions_addclosefrom_np(&m_actions, STDERR_FILENO + 1));
#endif
#endif
    }

    const posix_spawn_file_actions_t* actions() const noexcept
    {
        return &m_actions;
    }

    const posix_spawnattr_t* attributes() const noexcept
    {
        return &m_attributes;
    }

  private:
    posix_spawn_file_actions_t m_actions{};
    posix_spawnattr_t m_attributes{};
};

#endif

} // namespace

#if defined(_WIN32)

ChildProcess::ChildProcess(const std::filesystem::path& executable, const std::vector<std::string>& arguments)
{
    std::wstring commandLine = quoted(executable.wstring());
    for (const std::string& argument : arguments)
    {
        commandLine += L' ';
        commandLine += quoted(std::filesystem::path(argument).wstring());
    }

    JobAttribute job;
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.lpAttributeList = job.list();
    PROCESS_INFORMATION info{};
    if (!CreateProcessW(executable.c_str(), commandLine.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &startup.StartupInfo, &info))
    {
        throw lastError();
    }
    CloseHandle(info.hThread);
    m_process = info.hProcess;
}

ChildProcess::~ChildProcess()
{
    CloseHandle(m_process);
}

void ChildProcess::waitForExit() noexcept
{
    WaitForSingleObject(m_process, INFINITE);
}

void ChildProcess::kill() noexcept
{
    TerminateProcess(m_process, 1);
}

std::int64_t currentProcessId() noexcept
{
    return static_cast<std::int64_t>(GetCurrentProcessId());
}

#else

ChildProcess::ChildProcess(const std::filesystem::path& executable, const std::vector<std::string>& arguments)
{
    std::string path = executable.string();
    std::vector<std::string> storage = arguments;
    std::vector<char*> argv;
    argv.push_back(path.data());
    for (std::string& argument : storage)
    {
        argv.push_back(argument.data());
    }
    argv.push_back(nullptr);

    SpawnOptions options;
    options.closeFiles();
    pid_t pid = 0;
    checkSpawn(posix_spawn(&pid, path.c_str(), options.actions(), options.attributes(), argv.data(), environ));
    m_pid = pid;
}

ChildProcess::~ChildProcess() = default;

void ChildProcess::waitForExit() noexcept
{
    int status = 0;
    while (waitpid(m_pid, &status, 0) < 0 && errno == EINTR)
    {
    }
    m_exited.store(true, std::memory_order_release);
}

void ChildProcess::kill() noexcept
{
    if (!m_exited.load(std::memory_order_acquire))
    {
        ::kill(m_pid, SIGKILL);
    }
}

std::int64_t currentProcessId() noexcept
{
    return static_cast<std::int64_t>(getpid());
}

#endif

} // namespace sessionflow
