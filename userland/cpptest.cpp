#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <thread>
#include <typeinfo>
#include <vector>

namespace fs = std::filesystem;

struct Base {
    virtual ~Base() = default;
    virtual int id() const { return 1; }
};

struct Derived : Base {
    int id() const override { return 42; }
};

static int test_iostream_and_exceptions() {
    std::ostringstream oss;
    oss << "myos-cpp-" << 2026 << "-ok";
    if (oss.str() != "myos-cpp-2026-ok") {
        std::cerr << "FAIL: ostringstream mismatch\n";
        return 1;
    }

    bool caught = false;
    try {
        throw std::runtime_error("myos_cpp_exception_ok");
    } catch (const std::runtime_error& e) {
        if (std::string(e.what()) == "myos_cpp_exception_ok") {
            caught = true;
        }
    }
    if (!caught) {
        std::cerr << "FAIL: exception not caught\n";
        return 1;
    }

    Base* b = new Derived();
    Derived* d = dynamic_cast<Derived*>(b);
    bool rtti_ok = (d != nullptr && d->id() == 42 && std::string(typeid(*b).name()).find("Derived") != std::string::npos);
    delete b;
    if (!rtti_ok) {
        std::cerr << "FAIL: RTTI dynamic_cast/typeid failed\n";
        return 1;
    }

    std::cout << "CPP_IOSTREAM_EXC_RTTI_OK\n";
    return 0;
}

static int test_threads_and_mutex() {
    std::mutex mtx;
    int shared_counter = 0;
    std::atomic<int> atomic_counter{0};
    constexpr int kThreads = 4;
    constexpr int kIters = 10000;

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&]() {
            for (int i = 0; i < kIters; ++i) {
                atomic_counter.fetch_add(1, std::memory_order_relaxed);
                std::lock_guard<std::mutex> lk(mtx);
                shared_counter++;
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }

    if (shared_counter != kThreads * kIters || atomic_counter.load() != kThreads * kIters) {
        std::cerr << "FAIL: thread counters shared=" << shared_counter
                  << " atomic=" << atomic_counter.load() << "\n";
        return 1;
    }
    std::cout << "CPP_THREADS_MUTEX_OK count=" << shared_counter << "\n";
    return 0;
}

static int test_filesystem() {
    fs::path dir = "/tmp/cppfs_test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    if (!fs::create_directories(dir, ec)) {
        std::cerr << "FAIL: create_directories failed: " << ec.message() << "\n";
        return 1;
    }

    for (int i = 0; i < 3; ++i) {
        fs::path p = dir / ("file_" + std::to_string(i) + ".txt");
        std::ofstream ofs(p);
        ofs << "hello-cpp-fs-" << i << "\n";
    }

    int count = 0;
    uintmax_t total_bytes = 0;
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (entry.is_regular_file()) {
            count++;
            total_bytes += entry.file_size();
        }
    }
    fs::remove_all(dir, ec);

    if (count != 3 || total_bytes == 0) {
        std::cerr << "FAIL: filesystem count=" << count << " bytes=" << total_bytes << "\n";
        return 1;
    }
    std::cout << "CPP_FILESYSTEM_OK count=" << count << " bytes=" << total_bytes << "\n";
    return 0;
}

static int test_mlock_madvise() {
    size_t sz = 4096 * 4;
    void* p = mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        std::cerr << "FAIL: mmap failed\n";
        return 1;
    }
    std::memset(p, 0x5A, sz);
    int r1 = madvise(p, sz, MADV_WILLNEED);
    int r2 = mlock(p, sz);
    int r3 = munlock(p, sz);
    munmap(p, sz);
    if (r1 != 0 || r2 != 0 || r3 != 0) {
        std::cerr << "FAIL: madvise/mlock/munlock r1=" << r1 << " r2=" << r2 << " r3=" << r3 << "\n";
        return 1;
    }
    std::cout << "CPP_MMAP_MLOCK_OK\n";
    return 0;
}

int main() {
    if (test_iostream_and_exceptions() != 0) return 1;
    if (test_threads_and_mutex() != 0) return 1;
    if (test_filesystem() != 0) return 1;
    if (test_mlock_madvise() != 0) return 1;
    std::cout << "CPP_ALL_TESTS_PASSED\n";
    return 0;
}
