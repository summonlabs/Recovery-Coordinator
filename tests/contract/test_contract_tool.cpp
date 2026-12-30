// Recovery Coordinator - what docs/OPERATIONS.md promises about the tools.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "contract_common.hpp"

using namespace contract;

namespace {

struct Answer {
    int code{-1};
    std::string text{};
};

struct Bench {
    Folder folder;

    explicit Bench(const std::string& label) : folder("tool-" + label) {}

    [[nodiscard]] std::wstring at(const std::wstring& name) const { return (folder.path() / name).wstring(); }

    /// Runs one tool to its end. Its output goes to a file, or to a handle that
    /// takes nothing.
    [[nodiscard]] Answer run(const char* tool, const std::vector<std::wstring>& arguments, bool writable = true) const {
        std::wstring command = L"\"" + std::filesystem::path(tool).wstring() + L"\"";
        for (const std::wstring& argument : arguments) {
            command += L" \"" + argument + L"\"";
        }
        const std::filesystem::path out = folder.path() / "answer.txt";
        std::ofstream(out, std::ios::binary | std::ios::trunc).close();
        SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        HANDLE handle = CreateFileW(out.c_str(), writable ? GENERIC_WRITE : GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdOutput = handle;
        startup.hStdError = nullptr;
        PROCESS_INFORMATION process{};
        command.push_back(L'\0');
        const BOOL started = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                            nullptr, nullptr, &startup, &process);
        CloseHandle(handle);
        RC_REQUIRE_MSG(started != 0, "the tool could not be started");
        WaitForSingleObject(process.hProcess, INFINITE);
        DWORD code = 0;
        GetExitCodeProcess(process.hProcess, &code);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        return Answer{static_cast<int>(code), slurp(out)};
    }

    /// A journal with one completed execution, under the given name.
    void write_journal(const std::u8string& name) const {
        Journal journal;
        JournalOptions create;
        create.createIfMissing = true;
        RC_REQUIRE_OK(journal.open(folder.file(name), create, TimePoint{1000}, false, Duration{}));
        JournalLog log{journal};
        Desk desk;
        FixedClock clock{TimePoint{1000}};
        Engine engine{log, desk, clock, Engine::Options{}};
        RC_REQUIRE_OK(engine.open(Epoch{1}, "writer"));
        RC_REQUIRE_OK(engine.accept_authority(Domain::Power, power()));
        PlanDefinition plan;
        plan.name = "say \"go\"";
        plan.scope = "bench";
        plan.steps = {step(1, "do")};
        const PlanId id = RC_REQUIRE_OK(engine.propose_plan(plan));
        RC_REQUIRE_OK(engine.publish_plan(id));
        RC_REQUIRE_OK(engine.start_execution(id));
        RC_REQUIRE_OK(engine.tick());
        engine.shutdown();
    }
};

}  // namespace

// "snapshot never writes to the operator's journal", and neither does dump.
RC_TEST(reading_a_journal_leaves_every_byte_of_it) {
    Bench bench("torn");
    bench.write_journal(u8"journal.rcj");
    std::filesystem::remove(bench.at(L"journal.rcj.lock"));
    {
        std::ofstream stream(std::filesystem::path{bench.at(L"journal.rcj")}, std::ios::binary | std::ios::app);
        stream << "RCVREC01 half a record";
    }
    const std::string before = slurp(bench.at(L"journal.rcj"));
    for (const wchar_t* command : {L"snapshot", L"dump"}) {
        const Answer answer = bench.run(RECOVERYCTL_PATH, {command, L"--journal", bench.at(L"journal.rcj")});
        RC_REQUIRE_EQ(answer.code, 0);
        RC_REQUIRE(!answer.text.empty());
        RC_REQUIRE_MSG(slurp(bench.at(L"journal.rcj")) == before, "the journal was changed by reading it");
        RC_REQUIRE(!std::filesystem::exists(bench.at(L"journal.rcj.lock")));
    }
}

// "An operator can read durable state while the coordinator that owns it keeps
// running."
RC_TEST(a_journal_is_readable_while_its_coordinator_runs) {
    Bench bench("live");
    bench.write_journal(u8"journal.rcj");
    Journal owner;
    RC_REQUIRE_OK(owner.open(bench.folder.file(u8"journal.rcj"), JournalOptions{}, TimePoint{1000}, false, Duration{}));
    for (const wchar_t* command : {L"snapshot", L"dump"}) {
        const Answer answer = bench.run(RECOVERYCTL_PATH, {command, L"--journal", bench.at(L"journal.rcj")});
        RC_REQUIRE_EQ(answer.code, 0);
        RC_REQUIRE(!answer.text.empty());
    }
    RC_REQUIRE_OK(owner.append(RecordKind::Checkpoint, "{}"));
}

// "The same records as canonical JSON."
RC_TEST(the_json_dump_is_canonical_json) {
    Bench bench("json");
    bench.write_journal(u8"journal.rcj");
    const Answer answer = bench.run(RECOVERYCTL_PATH, {L"dump", L"--journal", bench.at(L"journal.rcj"), L"--json"});
    RC_REQUIRE_EQ(answer.code, 0);
    Journal journal;
    RC_REQUIRE_OK(journal.open(bench.folder.file(u8"journal.rcj"), JournalOptions{}, TimePoint{1000}, false, Duration{}));
    const std::vector<JournalRecord> records = RC_REQUIRE_OK(journal.read_all());
    std::istringstream lines(answer.text);
    std::string line;
    std::size_t index = 0;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        json::Decoder decoder(line);
        const auto value = decoder.decode();
        RC_REQUIRE_MSG(value.has_value(), "not JSON: " + line.substr(0, 120));
        RC_REQUIRE_EQ(json::encode(value.value()), line);
        RC_REQUIRE(index < records.size());
        RC_REQUIRE_EQ(value.value().object().at("payload").string(), records[index].payload);
        ++index;
    }
    RC_REQUIRE_EQ(index, records.size());
}

// A tool that ignores what it does not understand answers another question.
RC_TEST(arguments_a_tool_does_not_know_are_refused) {
    Bench bench("arguments");
    bench.write_journal(u8"journal.rcj");
    const std::wstring journal = bench.at(L"journal.rcj");
    const std::vector<std::vector<std::wstring>> wrong = {
        {L"verify", L"--journal", journal, L"--allow-creat"},
        {L"verify", L"--journal", journal, L"--journal", journal},
        {L"dump", L"--journal", journal, L"--jsn"},
        {L"dump", L"--journal", journal, L"extra"},
        {L"snapshot", L"--journal", journal, L"--epoch", L"9x"},
        {L"snapshot", L"--journal", journal, L"--epoch", L"-1"},
        {L"snapshot", L"--journal", journal, L"--epoch"}};
    std::string accepted;
    for (const auto& arguments : wrong) {
        const Answer answer = bench.run(RECOVERYCTL_PATH, arguments);
        if (answer.code != 2) {
            const std::u8string text = std::filesystem::path{arguments.back()}.u8string();
            accepted += " " + std::string(text.begin(), text.end()) + " (" + std::to_string(answer.code) + ")";
        }
    }
    const std::vector<std::vector<std::wstring>> wrong_child = {
        {L"--journal", bench.at(L"other.rcj"), L"--mode", L"open", L"--epoch", L"two"},
        {L"--journal", bench.at(L"other.rcj"), L"--mode", L"opne"},
        {L"--journal", bench.at(L"other.rcj"), L"--mode", L"open", L"--crash-atend"}};
    for (const auto& arguments : wrong_child) {
        const Answer answer = bench.run(COORDINATOR_CHILD_PATH, arguments);
        if (answer.code != 2 || std::filesystem::exists(bench.at(L"other.rcj"))) {
            const std::u8string text = std::filesystem::path{arguments.back()}.u8string();
            accepted += " child " + std::string(text.begin(), text.end()) + " (" + std::to_string(answer.code) + ")";
        }
        std::filesystem::remove(bench.at(L"other.rcj"));
    }
    RC_REQUIRE_MSG(accepted.empty(), "accepted:" + accepted);
}

RC_TEST(a_tool_finds_a_journal_under_every_name) {
    Bench bench("name");
    bench.write_journal(u8"journal-\u65e5\u672c.rcj");
    const Answer answer = bench.run(RECOVERYCTL_PATH, {L"verify", L"--journal", bench.at(L"journal-\u65e5\u672c.rcj")});
    RC_REQUIRE_EQ(answer.code, 0);
    RC_REQUIRE(answer.text.find("\xe6\x97\xa5") != std::string::npos);
}

// An answer that could not be written is not reported as given.
RC_TEST(an_answer_that_cannot_be_written_is_a_failure) {
    Bench bench("output");
    bench.write_journal(u8"journal.rcj");
    for (const wchar_t* command : {L"verify", L"dump", L"snapshot"}) {
        const Answer answer = bench.run(RECOVERYCTL_PATH, {command, L"--journal", bench.at(L"journal.rcj")}, false);
        RC_REQUIRE_MSG(answer.code != 0, "the lost answer was reported as success");
    }
}
