#ifndef RECOVERY_TOOLS_ARGUMENTS_HPP
#define RECOVERY_TOOLS_ARGUMENTS_HPP

// What both command line tools do with their command line and their output.

#include <cstdint>
#include <cstdio>
#include <exception>
#include <initializer_list>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
// After windows.h, which it needs.
#include <shellapi.h>
#endif

namespace recovery_tools {

// The arguments as UTF-8, which is what the library takes for a path. The
// narrow arguments of main() have lost every character the code page of the
// host does not know.
class Arguments {
public:
    Arguments(int argc, char** argv) {
#if defined(_WIN32)
        (void)argv;
        int count = 0;
        wchar_t** wide = CommandLineToArgvW(GetCommandLineW(), &count);
        for (int i = 0; i < count; ++i) {
            const int length = WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, nullptr, 0, nullptr, nullptr);
            std::string text(static_cast<std::size_t>(length), '\0');
            WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, text.data(), length, nullptr, nullptr);
            text.resize(static_cast<std::size_t>(length) - 1);
            text_.push_back(text);
        }
        if (wide != nullptr) {
            LocalFree(wide);
        }
        (void)argc;
#else
        text_.assign(argv, argv + argc);
#endif
        for (std::string& value : text_) {
            raw_.push_back(value.data());
        }
        raw_.push_back(nullptr);
    }

    [[nodiscard]] int count() const { return static_cast<int>(text_.size()); }
    [[nodiscard]] char** values() { return raw_.data(); }

private:
    std::vector<std::string> text_{};
    std::vector<char*> raw_{};
};

struct Option {
    std::string_view name;
    bool takesValue{true};
};

// Names what is wrong with the arguments from first on, or nothing. An option
// that is unknown here, given twice or left without its value is refused: a
// tool that ignored it would answer a question nobody asked.
[[nodiscard]] inline std::optional<std::string> problem_with(int argc, char** argv, int first,
                                                             std::initializer_list<Option> known) {
    std::set<std::string_view> given;
    for (int i = first; i < argc; ++i) {
        const std::string_view name{argv[i]};
        const Option* option = nullptr;
        for (const Option& candidate : known) {
            option = candidate.name == name ? &candidate : option;
        }
        if (option == nullptr) {
            return "unknown argument: " + std::string{name};
        }
        if (!given.insert(option->name).second) {
            return "given more than once: " + std::string{name};
        }
        if (option->takesValue && ++i >= argc) {
            return "no value for: " + std::string{name};
        }
    }
    return std::nullopt;
}

// A decimal number and nothing else.
[[nodiscard]] inline std::optional<std::uint64_t> number(const std::string& text) {
    std::uint64_t value = 0;
    if (text.empty()) {
        return std::nullopt;
    }
    for (const char c : text) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        const auto digit = static_cast<std::uint64_t>(c - '0');
        if (value > (0xffffffffffffffffull - digit) / 10u) {
            return std::nullopt;
        }
        value = value * 10u + digit;
    }
    return value;
}

// Runs one tool to its exit code. An answer that could not be written is not an
// answer.
template <typename Body>
[[nodiscard]] int run_tool(int argc, char** argv, const Body& body) {
    int code = 1;
    try {
        Arguments arguments{argc, argv};
        code = body(arguments.count(), arguments.values());
    } catch (const std::exception& failure) {
        std::fprintf(stderr, "failed: %s\n", failure.what());
        code = 1;
    }
    if (std::fflush(stdout) != 0 || std::ferror(stdout) != 0) {
        std::fprintf(stderr, "failed: the output could not be written\n");
        code = code == 0 ? 1 : code;
    }
    return code;
}

}  // namespace recovery_tools

#endif  // RECOVERY_TOOLS_ARGUMENTS_HPP
