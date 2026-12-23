// Takes the CXL memory away while a program keeps reading and writing it.
// The Guest image starts whatever program it finds in the shared directory, so this
// experiment is a program of its own and needs no new image.
#include "guest_runtime.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <mutex>
#include <numaif.h>
#include <numeric>
#include <pthread.h>
#include <regex>
#include <spawn.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace tierlab;
using Clock = std::chrono::steady_clock;
namespace {
constexpr std::size_t work_bytes = 128ULL * 1024 * 1024;
constexpr std::size_t work_pages = work_bytes / page_bytes;
constexpr std::size_t later_pages = 256;
constexpr std::uint64_t wait_limit_ms = 10000;
constexpr std::uint64_t settle_operations = 20000;
const fs::path memory_directory("/sys/devices/system/memory");

std::uint64_t since(Clock::time_point start) {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());
}

std::string trimmed(std::string text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == ' ')) text.pop_back();
    return text;
}

std::string block_state(const std::string& name) {
    return trimmed(text_file(memory_directory / name / "state"));
}

// The program that keeps working. Every step picks a page, checks all of it against the
// version it wrote last, and writes the next version.
class Worker {
public:
    explicit Worker(void* data) : data_(static_cast<std::uint64_t*>(data)), version_(work_pages, 1) {
        for (std::size_t page = 0; page < work_pages; ++page) write(page);
    }
    ~Worker() { stop(); }
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;
    void start() { thread_ = std::thread([this] { run(); }); }
    void stop() {
        stopping_ = true;
        if (thread_.joinable()) thread_.join();
    }
    json report() {
        return {{"operations", operations_.load()}, {"wrong_pages", wrong_.load()},
                {"longest_step_us", longest_us_.exchange(0)}};
    }
    void wait_for(std::uint64_t more) {
        const auto goal = operations_.load() + more;
        const auto start = Clock::now();
        while (operations_.load() < goal) {
            require(since(start) < wait_limit_ms, "The working program stopped making progress");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    std::uint64_t check_everything() {
        std::uint64_t wrong = 0;
        for (std::size_t page = 0; page < work_pages; ++page) wrong += !matches(page);
        return wrong;
    }

private:
    std::uint64_t value(std::size_t page, std::size_t word) const {
        return pattern(page * page_bytes + word * sizeof(std::uint64_t), version_[page]);
    }
    void write(std::size_t page) {
        for (std::size_t word = 0; word < page_bytes / sizeof(std::uint64_t); ++word)
            data_[page * page_bytes / sizeof(std::uint64_t) + word] = value(page, word);
    }
    bool matches(std::size_t page) const {
        for (std::size_t word = 0; word < page_bytes / sizeof(std::uint64_t); ++word)
            if (data_[page * page_bytes / sizeof(std::uint64_t) + word] != value(page, word)) return false;
        return true;
    }
    void run() {
        std::uint64_t random = pattern_seed;
        while (!stopping_) {
            random ^= random << 13;
            random ^= random >> 7;
            random ^= random << 17;
            const auto page = static_cast<std::size_t>(random % work_pages);
            const auto start = Clock::now();
            if (!matches(page)) ++wrong_;
            ++version_[page];
            write(page);
            const auto took = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
            if (took > longest_us_) longest_us_ = took;
            ++operations_;
        }
    }
    std::uint64_t* data_;
    std::vector<unsigned> version_;
    std::atomic<bool> stopping_{false};
    std::atomic<std::uint64_t> operations_{0}, wrong_{0}, longest_us_{0};
    std::thread thread_;
};

// The kernel's own record of moving pages: one list of the moves that worked, and the number of
// moves in which the kernel tried and nothing worked. While a block is stuck, the second one
// overflows quickly, so only its size is kept.
class MoveRecord {
public:
    MoveRecord() {
        open(moved_, "succeeded > 0");
        open(refused_, "succeeded == 0 && failed > 0");
    }
    json take(const std::string& stage) {
        std::ifstream trace(moved_ / "trace");
        json moves = json::array();
        for (std::string line; std::getline(trace, line);)
            if (line.find("mm_migrate_pages:") != std::string::npos) moves.push_back(trimmed(line));
        std::string example;
        std::ifstream refusals(refused_ / "trace");
        for (std::string line; std::getline(refusals, line);)
            if (line.find("mm_migrate_pages:") != std::string::npos) { example = trimmed(line); break; }
        json result{{"kind", "kernel_moves"}, {"stage", stage}, {"moves", moves}, {"lost_moves", count(moved_, "overrun")},
                    {"refused_times", count(refused_, "entries") + count(refused_, "overrun")}, {"refused_example", example}};
        for (const auto& path : {moved_, refused_}) std::ofstream(path / "trace", std::ios::trunc);
        return result;
    }

private:
    static void put(const fs::path& path, const std::string& text) {
        std::ofstream stream(path);
        stream << text;
        stream.flush();
        require(static_cast<bool>(stream), "Unable to write " + path.string());
    }
    static void open(const fs::path& path, const std::string& filter) {
        fs::create_directory(path);
        put(path / "events/migrate/mm_migrate_pages/filter", filter);
        put(path / "events/migrate/mm_migrate_pages/enable", "1");
    }
    static std::uint64_t count(const fs::path& path, const std::string& key) {
        std::uint64_t total = 0;
        for (const auto& cpu : fs::directory_iterator(path / "per_cpu")) {
            const auto text = text_file(cpu.path() / "stats");
            std::smatch match;
            require(std::regex_search(text, match, std::regex("(?:^|\\n)" + key + ": ([0-9]+)")), "Missing trace statistics");
            total += std::stoull(match[1]);
        }
        return total;
    }
    const fs::path moved_{"/sys/kernel/tracing/instances/live_moved"};
    const fs::path refused_{"/sys/kernel/tracing/instances/live_refused"};
};

// One write to a block's state file, on its own thread, because the kernel does not come back
// while a page cannot be moved. A signal is the documented way to make it give up.
struct StateWrite {
    int error = 0;
    bool interrupted = false;
    std::uint64_t waited_ms = 0;
};
void wake(int) {}
StateWrite write_state(const std::string& name, const std::string& value) {
    const auto path = (memory_directory / name / "state").string();
    std::mutex mutex;
    std::condition_variable changed;
    bool finished = false;
    StateWrite result;
    const auto start = Clock::now();
    std::thread writer([&] {
        int error = 0;
        const int file = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
        if (file < 0 || ::write(file, value.data(), value.size()) != static_cast<ssize_t>(value.size()))
            error = errno;
        if (file >= 0) ::close(file);
        const std::lock_guard<std::mutex> guard(mutex);
        result.error = error;
        finished = true;
        changed.notify_one();
    });
    std::unique_lock<std::mutex> lock(mutex);
    while (!changed.wait_for(lock, std::chrono::milliseconds(result.interrupted ? 100 : wait_limit_ms),
                             [&] { return finished; })) {
        result.interrupted = true;
        ::pthread_kill(writer.native_handle(), SIGUSR1);
    }
    result.waited_ms = since(start);
    lock.unlock();
    writer.join();
    return result;
}

// Physical address of a page, which tells which memory block holds it. Needs root.
std::uint64_t physical_address(const void* address) {
    const int file = ::open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    require(file >= 0, "Unable to open pagemap");
    std::uint64_t entry = 0;
    const auto offset = static_cast<off_t>(reinterpret_cast<std::uintptr_t>(address) / page_bytes * sizeof(entry));
    const auto got = ::pread(file, &entry, sizeof(entry), offset);
    ::close(file);
    require(got == static_cast<ssize_t>(sizeof(entry)) && (entry >> 63) != 0, "Page is not present");
    const auto frame = entry & ((1ULL << 55) - 1);
    require(frame != 0, "Page frame number is hidden");
    return frame * page_bytes;
}

json place(const Mapping& mapping, std::size_t pages) {
    LinuxMigrator migrator(reinterpret_cast<std::uintptr_t>(mapping.data()), pages * page_bytes, page_bytes);
    std::vector<std::uint64_t> ids(pages);
    std::iota(ids.begin(), ids.end(), 0);
    const auto query = migrator.query(ids);
    require(query.rc == 0 && query.error == 0, "The kernel did not say where the pages are");
    return query.status;
}

// The rule the kernel keeps for this memory: which nodes may be used for it.
json allowed_nodes(const Mapping& mapping) {
    int mode = -1;
    unsigned long nodes = 0;
    require(::get_mempolicy(&mode, &nodes, sizeof(nodes) * 8, mapping.data(), MPOL_F_ADDR) == 0,
            "Unable to read the memory rule");
    json list = json::array();
    for (unsigned node = 0; node < sizeof(nodes) * 8; ++node) if (nodes >> node & 1UL) list.push_back(node);
    return {{"bind", mode == MPOL_BIND}, {"nodes", list}};
}

// A second program that asked for memory "only from the CXL node" and needs more of it later.
// It is the first one to be killed if the kernel runs out of memory it may use.
int later_program(int slow) {
    std::ofstream("/proc/self/oom_score_adj") << "1000";
    Mapping mapping(later_pages * page_bytes, slow);
    auto* bytes = static_cast<volatile unsigned char*>(mapping.data());
    bytes[0] = 1;
    std::cout << json{{"first_page_node", place(mapping, 1)[0]}, {"rule", allowed_nodes(mapping)}}.dump() << std::endl;
    std::string go;
    std::getline(std::cin, go);
    for (std::size_t page = 1; page < later_pages; ++page) bytes[page * page_bytes] = 1;
    std::cout << json{{"nodes", place(mapping, later_pages)}, {"rule", allowed_nodes(mapping)}}.dump() << std::endl;
    return 0;
}

struct Child {
    pid_t pid = -1;
    int input = -1;
    FILE* output = nullptr;
    std::string line() {
        std::string text;
        for (int c = std::fgetc(output); c != EOF && c != '\n'; c = std::fgetc(output)) text.push_back(static_cast<char>(c));
        return text;
    }
};
// posix_spawn, not fork: a forked copy would share the working pages with their owner.
Child spawn(const std::vector<std::string>& words) {
    std::array<int, 2> to{}, from{};
    require(::pipe2(to.data(), O_CLOEXEC) == 0 && ::pipe2(from.data(), O_CLOEXEC) == 0, "Unable to open pipes");
    posix_spawn_file_actions_t actions;
    ::posix_spawn_file_actions_init(&actions);
    ::posix_spawn_file_actions_adddup2(&actions, to[0], 0);
    ::posix_spawn_file_actions_adddup2(&actions, from[1], 1);
    ::posix_spawn_file_actions_adddup2(&actions, from[1], 2);
    std::vector<char*> argv;
    for (const auto& word : words) argv.push_back(const_cast<char*>(word.c_str()));
    argv.push_back(nullptr);
    Child child;
    const int error = ::posix_spawnp(&child.pid, argv[0], &actions, nullptr, argv.data(), environ);
    ::posix_spawn_file_actions_destroy(&actions);
    ::close(to[0]);
    ::close(from[1]);
    require(error == 0, "Unable to start " + words[0]);
    child.input = to[1];
    child.output = ::fdopen(from[0], "r");
    return child;
}
int finish(Child& child) {
    if (child.input >= 0) ::close(child.input);
    std::fclose(child.output);
    int status = 0;
    require(::waitpid(child.pid, &status, 0) == child.pid, "Lost a child process");
    return status;
}

void experiment(int fast, int slow, const fs::path& output, const std::string& self,
                const std::function<void(json)>& emit) {
    const auto topology = json::parse(text_file(output / "topology.json"));
    Mapping work(work_bytes, slow), held(page_bytes, slow);
    Worker worker(work.data());
    write_pattern(held.data(), 1, page_bytes);
    auto snapshot = [&](const std::string& stage) {
        emit({{"kind", "snapshot"}, {"stage", stage}, {"nodes", place(work, work_pages)},
              {"held_node", place(held, 1)[0]}, {"worker", worker.report()}});
    };

    // The page that is being handed over: it is in a pipe and nobody has read it yet.
    std::array<int, 2> pipe{};
    require(::pipe2(pipe.data(), O_CLOEXEC) == 0, "Unable to open a pipe");
    iovec part{held.data(), page_bytes};
    require(::vmsplice(pipe[1], &part, 1, 0) == static_cast<ssize_t>(page_bytes), "Unable to hand the page over");
    const auto address = physical_address(held.data());
    std::vector<std::string> order;
    std::string blocked;
    for (const auto& block : topology.at("blocks")) {
        const auto start = block.at("start").get<std::uint64_t>();
        const auto name = block.at("name").get<std::string>();
        if (address >= start && address - start < block.at("size").get<std::uint64_t>()) blocked = name;
        else order.push_back(name);
    }
    require(!blocked.empty(), "The page in the pipe is not on the CXL memory");
    order.push_back(blocked);  // Last, so that there is something to put back when it gets stuck.
    emit({{"kind", "handed_over"}, {"bytes", page_bytes}, {"physical_address", address},
          {"block", blocked}, {"order", order}});

    auto later = spawn({self, "later", std::to_string(slow)});
    emit({{"kind", "later_ready"}, {"answer", json::parse(later.line())}});
    worker.start();
    worker.wait_for(settle_operations);
    snapshot("working");

    auto request = [&](const std::string& stage, const std::string& name, const std::string& value) {
        const auto before = block_state(name);
        const auto result = write_state(name, value);
        const auto after = block_state(name);
        emit({{"kind", "write"}, {"stage", stage}, {"block", name}, {"before", before}, {"requested", value},
              {"after", after}, {"errno", result.error}, {"interrupted", result.interrupted},
              {"waited_ms", result.waited_ms}, {"worker", worker.report()}});
        return result.error == 0;
    };

    MoveRecord record;
    std::vector<std::string> gone;
    for (const auto& name : order) if (request("first_try", name, "offline")) gone.push_back(name);
    require(gone.size() == order.size() - 1 && gone.back() != blocked, "The block with the page in the pipe did not get stuck");
    worker.wait_for(settle_operations);
    snapshot("stuck");
    emit(record.take("first_try"));

    for (auto name = gone.rbegin(); name != gone.rend(); ++name)
        require(request("put_back", *name, "online_movable"), "A block could not be put back");
    worker.wait_for(settle_operations);
    snapshot("put_back");

    // Give the data back to the CXL memory, so that the second try starts like the first one.
    LinuxMigrator migrator(reinterpret_cast<std::uintptr_t>(work.data()), work_bytes, page_bytes);
    std::uint64_t asked = 0;
    for (int round = 0; round < 5; ++round) {
        const auto nodes = place(work, work_pages).get<std::vector<int>>();
        std::vector<std::uint64_t> batch;
        for (std::size_t page = 0; page < work_pages; ++page) {
            if (nodes[page] == fast) batch.push_back(page);
            if (batch.size() == batch_limit || (page + 1 == work_pages && !batch.empty())) {
                migrator.move(batch, slow);
                asked += batch.size();
                batch.clear();
            }
        }
    }
    emit({{"kind", "moved_again"}, {"asked_pages", asked}});
    snapshot("second_start");
    emit(record.take("moved_again"));

    // Somebody reads the pipe: from now on nobody holds the page.
    std::vector<std::uint64_t> copy(page_bytes / sizeof(std::uint64_t));
    require(::read(pipe[0], copy.data(), page_bytes) == static_cast<ssize_t>(page_bytes), "Unable to read the pipe");
    ::close(pipe[0]);
    ::close(pipe[1]);
    emit({{"kind", "taken_over"}, {"wrong_words", verify_pattern(copy.data(), 1, page_bytes)}});

    for (const auto& name : order)
        require(request("second_try", name, "offline"), "A block did not go offline in the second try");
    worker.wait_for(settle_operations);
    snapshot("empty");
    emit(record.take("second_try"));

    const auto dax = topology.at("daxdev").get<std::string>(), region = topology.at("region").get<std::string>();
    for (const auto& words : std::vector<std::vector<std::string>>{
             {"daxctl", "reconfigure-device", "--mode=devdax", dax},
             {"cxl", "disable-region", region}, {"cxl", "destroy-region", region}}) {
        auto child = spawn(words);
        std::string text;
        for (int c = std::fgetc(child.output); c != EOF; c = std::fgetc(child.output)) text.push_back(static_cast<char>(c));
        const int status = finish(child);
        emit({{"kind", "command"}, {"argv", words}, {"status", status}, {"output", text}});
        require(status == 0, "Failed: " + words[0] + " " + words[1]);
    }
    json remaining = json::array();
    for (const auto& name : order) if (fs::exists(memory_directory / name)) remaining.push_back({{"block", name}, {"state", block_state(name)}});
    emit({{"kind", "removed"}, {"blocks", remaining},
          {"region_exists", fs::exists(fs::path("/sys/bus/cxl/devices") / region)},
          {"dax_exists", fs::exists(fs::path("/sys/bus/dax/devices") / dax)}});
    worker.wait_for(settle_operations);

    // The other program needs more memory now, and its rule still names the node that is gone.
    require(::write(later.input, "\n", 1) == 1, "The other program is gone");
    const auto answer = later.line();
    const int status = finish(later);
    emit({{"kind", "later_asked"}, {"answer", answer.empty() ? json() : json::parse(answer)},
          {"exit_code", WIFEXITED(status) ? json(WEXITSTATUS(status)) : json()},
          {"signal", WIFSIGNALED(status) ? json(WTERMSIG(status)) : json()}});

    worker.wait_for(settle_operations);
    snapshot("removed");
    worker.stop();
    emit({{"kind", "finished"}, {"checked_pages", work_pages}, {"wrong_pages", worker.check_everything()},
          {"worker", worker.report()}});
}
}  // namespace

int main(int argc, char** argv) {
    const std::string first = argc > 1 ? argv[1] : "";
    if (first == "--help") {
        std::cout << "live_offline migrate --fast-node N --slow-node N --output DIR --run-id RUN\n";
        return 0;
    }
    try {
        if (first == "later") {
            require(argc == 3, "Invalid arguments");
            return later_program(std::stoi(argv[2]));
        }
        int fast = -1, slow = -1;
        fs::path output;
        std::string run_id;
        // "migrate" is the name under which the image prepares the CXL memory and starts a program.
        require(argc == 10 && first == "migrate", "Invalid arguments");
        for (int i = 2; i < argc; i += 2) {
            const std::string key(argv[i]), value(argv[i + 1]);
            if (key == "--fast-node") fast = std::stoi(value);
            else if (key == "--slow-node") slow = std::stoi(value);
            else if (key == "--output") output = value;
            else if (key == "--run-id") run_id = value;
            else throw std::runtime_error("Unknown argument: " + key);
        }
        require(fast >= 0 && slow >= 0 && fast != slow && !output.empty() &&
                std::regex_match(run_id, std::regex("[A-Za-z0-9][A-Za-z0-9._-]{0,79}")), "Invalid arguments");
        guest_guard();
        check_node(fast);
        check_node(slow);
        struct sigaction action {};
        action.sa_handler = wake;  // Without SA_RESTART, so that the blocked write returns EINTR.
        require(::sigaction(SIGUSR1, &action, nullptr) == 0, "sigaction failed");
        std::ofstream raw(output / "live-offline.jsonl");
        const auto start = Clock::now();
        const auto emit = [&](json event) {
            event["schema_version"] = 1;
            event["run_id"] = run_id;
            event["scenario"] = "live-offline";
            event["evidence_basis"] = "guest_kernel_measured";
            event["at_ms"] = since(start);
            raw << event.dump() << '\n';
            raw.flush();
            require(static_cast<bool>(raw), "Unable to write the raw evidence");
        };
        experiment(fast, slow, output, argv[0], emit);
        std::cout << "live offline: finished\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "live offline: FAIL: " << error.what() << '\n';
        return 1;
    }
}
