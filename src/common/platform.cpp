#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
// clang-format off
#include <windows.h>
#include <psapi.h>
// clang-format on
#elif defined(__APPLE__)
#include <mach/mach_init.h>
#include <mach/task.h>
#else
#include <sys/resource.h>
#endif

#include "common/platform.h"

namespace ptpn
{

std::size_t get_memory_usage_mb()
{
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS pmc;
    if (GetCurrentProcess() != nullptr && GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
    {
        return pmc.WorkingSetSize / 1024 / 1024;
    }
    return 0;
#elif defined(__APPLE__)
    const task_t task = mach_task_self();
    struct task_basic_info t_info{};
    mach_msg_type_number_t t_info_count = TASK_BASIC_INFO_COUNT;
    if (task_info(task, TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&t_info), &t_info_count) == KERN_SUCCESS)
    {
        return t_info.resident_size / 1024 / 1024;
    }
    return 0;
#else
    struct rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) == 0)
    {
        return static_cast<std::size_t>(usage.ru_maxrss) / 1024;
    }
    return 0;
#endif
}

std::size_t get_peak_memory_usage_kb()
{
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS pmc;
    if (GetCurrentProcess() != nullptr && GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
    {
        return pmc.PeakWorkingSetSize / 1024;
    }
    return 0;
#elif defined(__APPLE__)
    struct task_basic_info t_info{};
    mach_msg_type_number_t t_info_count = TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&t_info), &t_info_count) ==
        KERN_SUCCESS)
    {
        return t_info.resident_size_max / 1024;
    }
    return 0;
#else
    struct rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) == 0)
    {
        return static_cast<std::size_t>(usage.ru_maxrss);
    }
    return 0;
#endif
}

bool finish_output(std::ofstream &out)
{
    out.flush();
    if (!out)
    {
        return false;
    }
    out.close();
    return static_cast<bool>(out);
}

bool write_text_file(const std::string &path, std::string_view contents)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out.is_open())
    {
        return false;
    }
    out.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    return finish_output(out);
}

} // namespace ptpn
