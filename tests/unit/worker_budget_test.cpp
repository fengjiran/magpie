#include "../../src/worker_budget.hpp"
#include <magpie/thread_pool.hpp>

#include <gtest/gtest.h>
#include <sched.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

class QuotaTree {
public:
    QuotaTree() {
        auto name = (std::filesystem::temp_directory_path() / "magpie-cpu-XXXXXX").string();
        if (mkdtemp(name.data()) == nullptr) {
            throw std::runtime_error("mkdtemp failed");
        }
        root_ = name;
        std::filesystem::create_directories(root_ / "mounted group" / "leaf");
    }

    ~QuotaTree() {
        std::error_code error;
        std::filesystem::remove_all(root_, error);
    }

    void write(std::string_view child, std::string_view value) const {
        const auto dir = root_ / "mounted group" / child;
        std::ofstream output(dir / "cpu.max");
        output << value << '\n';
        if (!output) {
            throw std::runtime_error("cannot write quota fixture");
        }
    }

    std::size_t limit(const char* membership, std::size_t available = 16) const {
        std::istringstream group(membership);
        std::istringstream mounts("40 30 0:9 /different /nonexistent rw - cgroup2 none rw\n"
                                  "41 30 0:9 /service " + root_.string() +
                                  "/mounted\\040group rw - cgroup2 none rw\n");
        return magpie::detail::apply_cpu_quota(available, group, mounts);
    }

private:
    std::filesystem::path root_;
};

TEST(WorkerBudget, UsesTightestVisibleAncestorAndRoundsFractionalQuotaUp) {
    QuotaTree tree;
    tree.write("leaf", "max 100000");
    tree.write("", "150000 100000");
    EXPECT_EQ(tree.limit("2:cpu:/legacy\n0::/service/leaf\n"), 2U);
    EXPECT_EQ(tree.limit("0::/service\n"), 2U);
    EXPECT_EQ(tree.limit("0::/service/leaf\n", 1), 1U);
    tree.write("leaf", "1000 100000");
    EXPECT_EQ(tree.limit("0::/service/leaf\n"), 1U);
}

TEST(WorkerBudget, IgnoresUnreadableHierarchyAndMalformedQuota) {
    QuotaTree tree;
    tree.write("", "100000 0");
    tree.write("leaf", "18446744073709551616 100000");
    EXPECT_EQ(tree.limit("0::/service/leaf\n"), 16U);
    EXPECT_EQ(tree.limit("0::/service-other/leaf\n"), 16U);
    EXPECT_EQ(tree.limit("0::/service/../leaf\n"), 16U);
    EXPECT_EQ(tree.limit("2:cpu:/legacy\n"), 16U);
}

TEST(WorkerBudget, AutomaticSizingHonorsCallingThreadAffinity) {
    // Restrict only this test thread, so its parent and other tests retain their CPU set.
    std::thread caller([] {
        const int current_cpu = sched_getcpu();
        ASSERT_GE(current_cpu, 0);
        ASSERT_LT(current_cpu, CPU_SETSIZE);
        cpu_set_t single;
        CPU_ZERO(&single);
        CPU_SET(current_cpu, &single);
        ASSERT_EQ(sched_setaffinity(0, sizeof(single), &single), 0);
        const magpie::ThreadPool automatic;
        EXPECT_EQ(automatic.worker_count(), 1U);
        const magpie::ThreadPool explicit_size({.worker_count = 2, .exception_handler = {}});
        EXPECT_EQ(explicit_size.worker_count(), 2U);
    });
    caller.join();
}

}  // namespace
