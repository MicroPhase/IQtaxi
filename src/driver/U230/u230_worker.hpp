#pragma once

#ifdef __linux__
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <sched.h>
#include <stdexcept>
#include <string>
#include <system_error>
#endif

namespace sdr { namespace driver { namespace u230 {

struct WorkerCpus {
#ifdef __linux__
    cpu_set_t mask{};
#endif
};

inline WorkerCpus realtime_cpu(const char* key)
{
    WorkerCpus cpus;
#ifdef __linux__
    const auto* value = std::getenv(key);
    if (!value) return cpus;
    const auto* end = value + std::strlen(value);
    for (;;) {
        unsigned cpu = 0;
        const auto result = std::from_chars(value, end, cpu);
        if (result.ec != std::errc{} || cpu >= CPU_SETSIZE || CPU_ISSET(cpu,&cpus.mask) ||
            (result.ptr != end && *result.ptr != ','))
            throw std::invalid_argument(std::string(key) + " requires distinct comma-separated CPU numbers");
        CPU_SET(cpu,&cpus.mask);
        if (result.ptr == end) break;
        value = result.ptr + 1;
    }
#else
    (void)key;
#endif
    return cpus;
}

#ifdef __linux__
inline void set_worker_cpu(pthread_t thread, const char* name, const WorkerCpus& cpus)
{
    if (!CPU_COUNT(&cpus.mask)) return;
    const int err = pthread_setaffinity_np(thread,sizeof(cpus.mask),&cpus.mask);
    if (err) throw std::system_error(err,std::generic_category(),std::string(name)+" CPU affinity");
}
#endif

inline void configure_worker(const char* name, const WorkerCpus& cpu)
{
#ifdef __linux__
    pthread_setname_np(pthread_self(),name);
    set_worker_cpu(pthread_self(),name,cpu);
#else
    (void)name;
    (void)cpu;
#endif
}

}}}
