// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <shellapi.h>
#include <windows.h>

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace {

std::wstring QuoteArgument(std::wstring_view argument) {
    std::wstring quoted{L"\""};
    std::size_t backslashes = 0;
    for (const wchar_t character : argument) {
        if (character == L'\\') {
            ++backslashes;
            continue;
        }
        if (character == L'"') {
            quoted.append(backslashes * 2 + 1, L'\\');
            quoted.push_back(L'"');
            backslashes = 0;
            continue;
        }
        quoted.append(backslashes, L'\\');
        backslashes = 0;
        quoted.push_back(character);
    }
    quoted.append(backslashes * 2, L'\\');
    quoted.push_back(L'"');
    return quoted;
}

bool IsValidHandle(HANDLE handle) {
    return handle != nullptr && handle != INVALID_HANDLE_VALUE;
}

void ShowError(const std::wstring& message) {
    MessageBoxW(nullptr, message.c_str(), L"MAJKA", MB_OK | MB_ICONERROR);
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    std::vector<wchar_t> module_path(32768);
    const DWORD module_length =
        GetModuleFileNameW(nullptr, module_path.data(), static_cast<DWORD>(module_path.size()));
    if (module_length == 0 || module_length >= module_path.size()) {
        ShowError(L"Could not determine the Majka launcher folder.");
        return 1;
    }

    const std::filesystem::path launcher_path(std::wstring(module_path.data(), module_length));
    const std::filesystem::path launcher_dir = launcher_path.parent_path();
    const std::filesystem::path emulator_path = launcher_dir / L"shadPS4.exe";
    std::error_code filesystem_error;
    if (!std::filesystem::exists(emulator_path, filesystem_error) || filesystem_error) {
        ShowError(L"shadPS4.exe must be placed beside Majka.exe.");
        return 1;
    }

    // QtLauncher portable mode is rooted at the directory containing "launcher" and "user".
    // Preserve that working directory so the emulator sees the same portable profile.
    const std::filesystem::path current_dir = std::filesystem::current_path(filesystem_error);
    const bool has_portable_root =
        !filesystem_error && (std::filesystem::exists(current_dir / L"launcher") ||
                              std::filesystem::exists(current_dir / L"user"));
    if (!has_portable_root && !SetCurrentDirectoryW(launcher_dir.c_str())) {
        ShowError(L"Could not set the Majka working directory.");
        return 1;
    }

    int argument_count = 0;
    LPWSTR* arguments = CommandLineToArgvW(GetCommandLineW(), &argument_count);
    if (arguments == nullptr) {
        ShowError(L"Could not read the launch arguments.");
        return 1;
    }

    std::wstring command_line = QuoteArgument(emulator_path.wstring());
    command_line += L" --big-picture --same-process";
    for (int index = 1; index < argument_count; ++index) {
        command_line.push_back(L' ');
        command_line += QuoteArgument(arguments[index]);
    }
    LocalFree(arguments);

    std::vector<wchar_t> mutable_command(command_line.begin(), command_line.end());
    mutable_command.push_back(L'\0');

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    const HANDLE standard_input = GetStdHandle(STD_INPUT_HANDLE);
    const HANDLE standard_output = GetStdHandle(STD_OUTPUT_HANDLE);
    const HANDLE standard_error = GetStdHandle(STD_ERROR_HANDLE);
    const bool inherit_standard_handles = IsValidHandle(standard_input) &&
                                          IsValidHandle(standard_output) &&
                                          IsValidHandle(standard_error);
    if (inherit_standard_handles) {
        SetHandleInformation(standard_input, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
        SetHandleInformation(standard_output, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
        SetHandleInformation(standard_error, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = standard_input;
        startup.hStdOutput = standard_output;
        startup.hStdError = standard_error;
    }

    PROCESS_INFORMATION process{};
    const BOOL started =
        CreateProcessW(emulator_path.c_str(), mutable_command.data(), nullptr, nullptr,
                       inherit_standard_handles, 0, nullptr, nullptr, &startup, &process);
    if (!started) {
        ShowError(L"Could not start shadPS4.exe. Windows error: " +
                  std::to_wstring(GetLastError()));
        return 1;
    }

    CloseHandle(process.hThread);
    const DWORD wait_result = WaitForSingleObject(process.hProcess, INFINITE);
    DWORD exit_code = 1;
    if (wait_result == WAIT_OBJECT_0)
        GetExitCodeProcess(process.hProcess, &exit_code);
    CloseHandle(process.hProcess);
    return static_cast<int>(exit_code);
}
