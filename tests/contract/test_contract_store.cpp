// Recovery Coordinator - what the README promises about files, processes and the
// synthetic authority.
#include <chrono>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// After windows.h, which it needs.
#include <shellapi.h>
#endif

#include "contract_common.hpp"
#include "recovery/lockfile.hpp"
#include "recovery/process.hpp"
#include "recovery/time.hpp"

using namespace contract;

namespace {

[[nodiscard]] JournalOptions creating() {
    JournalOptions options;
    options.createIfMissing = true;
    return options;
}

#if defined(_WIN32)
/// Started with RC_CONTRACT_ECHO in its environment, this program writes its
/// arguments to that file, one on each line, and ends.
[[nodiscard]] bool echo_arguments() {
    wchar_t target[4096];
    const DWORD length = GetEnvironmentVariableW(L"RC_CONTRACT_ECHO", target, 4096);
    if (length == 0 || length >= 4096) {
        return false;
    }
    int count = 0;
    wchar_t** arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    std::ofstream stream(std::filesystem::path{target}, std::ios::binary | std::ios::trunc);
    for (int i = 1; i < count; ++i) {
        const std::u8string text = std::filesystem::path{arguments[i]}.u8string();
        stream << std::string(text.begin(), text.end()) << '\n';
    }
    stream.close();
    LocalFree(arguments);
    ExitProcess(0);
}
[[maybe_unused]] const bool echoed = echo_arguments();
#endif

}  // namespace

// Paths are UTF-8 text, whatever the code page of the host can say.
RC_TEST(a_journal_opens_under_every_name) {
    Folder folder("name");
    const std::string path = folder.file(u8"\u0416\u65e5\u672c\u00e9/journal.rcj");
    Journal journal;
    RC_REQUIRE_OK(journal.open(path, creating(), TimePoint{1}, false, Duration{}));
    RC_REQUIRE_OK(journal.append(RecordKind::Checkpoint, "{}"));
    RC_REQUIRE_EQ(RC_REQUIRE_OK(journal.read_all()).size(), std::size_t{1});
    RC_REQUIRE(fileio::absolute_path(path).find("\xe6\x97\xa5") != std::string::npos);
}

// An open journal is one file, also after the working directory has changed.
RC_TEST(an_open_journal_is_read_after_the_working_directory_changed) {
    Folder folder("directory");
    const std::filesystem::path before = std::filesystem::current_path();
    std::filesystem::create_directories(folder.path() / "elsewhere");
    std::filesystem::current_path(folder.path());
    Journal journal;
    const bool opened = journal.open("journal.rcj", creating(), TimePoint{1}, false, Duration{}).has_value();
    const bool written = opened && journal.append(RecordKind::Checkpoint, "{}").has_value();
    std::filesystem::current_path(folder.path() / "elsewhere");
    const auto records = journal.read_all();
    std::filesystem::current_path(before);
    RC_REQUIRE(opened && written);
    RC_REQUIRE_MSG(records.has_value(), "the open journal is not found any more");
    RC_REQUIRE_EQ(records.value().size(), std::size_t{1});
}

// "The destination is left untouched" when a publication fails.
RC_TEST(a_publication_that_fails_leaves_the_destination) {
    Folder folder("publish");
    const std::filesystem::path target = folder.path() / "target";
    std::filesystem::create_directories(target);
    const auto published = fileio::publish_atomically(folder.file(u8"target"), {1, 2, 3});
    RC_REQUIRE(!published.has_value());
    RC_REQUIRE(std::filesystem::is_directory(target));
    RC_REQUIRE(!std::filesystem::exists(folder.path() / "target.staging"));
}

// A budget is how long to wait at most, however large it is.
RC_TEST(a_lock_is_waited_for_with_the_largest_budget) {
    Folder folder("lock");
    const std::string path = folder.file(u8"journal.lock");
    recovery::LockFile holder;
    RC_REQUIRE_OK(holder.try_acquire(path));
    std::thread release([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        holder.release();
    });
    recovery::LockFile waiting;
    const auto acquired = waiting.acquire(path, Duration{~NanoCount{0}}, TimePoint{});
    release.join();
    RC_REQUIRE_MSG(acquired.has_value(), "the wait ended before the lock was free");
}

RC_TEST(a_day_that_does_not_exist_is_not_an_instant) {
    RC_REQUIRE(!parse_rfc3339("2026-02-31T00:00:00Z").has_value());
    RC_REQUIRE(!parse_rfc3339("2026-02-29T00:00:00Z").has_value());
    RC_REQUIRE(!parse_rfc3339("2026-04-31T00:00:00Z").has_value());
    RC_REQUIRE(parse_rfc3339("2028-02-29T00:00:00Z").has_value());
}

#if defined(_WIN32)
// A child gets exactly the arguments it was given.
RC_TEST(a_child_receives_its_arguments_unchanged) {
    Folder folder("child");
    const std::filesystem::path echo = folder.path() / "echo.txt";
    SetEnvironmentVariableW(L"RC_CONTRACT_ECHO", echo.wstring().c_str());
    process::SpawnOptions options;
    options.executable = process::current_executable();
    options.arguments = {"plain", "", "C:\\a folder\\", "say \"no\"", "back\\\\\"slash", "\xe6\x97\xa5\xe6\x9c\xac"};
    options.stdoutFile = folder.file(u8"out-\u65e5.txt");
    const process::Result_ finished = process::run(options);
    SetEnvironmentVariableW(L"RC_CONTRACT_ECHO", nullptr);
    RC_REQUIRE_MSG(finished.ok(), finished.error);
    std::string expected;
    for (const std::string& argument : options.arguments) {
        expected += argument + "\n";
    }
    RC_REQUIRE_EQ(slurp(echo), expected);
    RC_REQUIRE(std::filesystem::exists(folder.path() / L"out-\u65e5.txt"));
}
#endif

// The synthetic authority "enforces exactly-once application per idempotency
// key", and a question about an old request changes nothing.
RC_TEST(asking_about_an_old_request_does_not_repeat_its_effect) {
    synthetic::World world;
    synthetic::Adapter adapter{world, synthetic::Adapter::Options{}};
    const auto request = [](const std::string& key, const std::string& value) {
        const std::string effect =
            "{\"effect\":\"{\\\"domain\\\":\\\"power\\\",\\\"key\\\":\\\"feed\\\",\\\"value\\\":\\\"" + value + "\\\"}\"}";
        return Request{"power", "set-feed", effect, Digest::of(effect), key,
                       RequestContext{key, Epoch{1}, key, "power"}, false, false, AttemptKind::Forward, "power"};
    };
    RC_REQUIRE_OK(adapter.dispatch(request("first", "B")));
    RC_REQUIRE_OK(adapter.dispatch(request("second", "A")));
    const std::uint64_t generation = world.generation(Domain::Power);
    RC_REQUIRE_OK(adapter.inspect(request("first", "B")));
    RC_REQUIRE_OK(adapter.dispatch(request("first", "B")));
    RC_REQUIRE_EQ(world.readings(Domain::Power).at("feed").canonical(), Reading::text("A").canonical());
    RC_REQUIRE_EQ(world.generation(Domain::Power), generation);
}
