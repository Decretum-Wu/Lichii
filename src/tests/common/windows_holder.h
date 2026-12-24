#pragma once
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <catch2/catch_test_macros.hpp>
namespace fs = std::filesystem;
// Another process that holds a file open until its flag file is deleted.
struct Holder {
    fs::path flag;
    FILE* pipe{};

    Holder(const fs::path& file, const std::string& access, const std::string& share,
           const fs::path& flag_file)
        : flag{flag_file} {
        std::ofstream{flag} << "held";
        const auto command = "powershell -NoProfile -Command \"$f=[IO.File]::Open('" +
                             file.string() + "','Open','" + access + "','" + share +
                             "'); [Console]::Out.WriteLine('ready'); [Console]::Out.Flush(); while "
                             "(Test-Path '" +
                             flag.string() + "') { Start-Sleep -Milliseconds 50 }; $f.Close()\"";
        pipe = _popen(command.c_str(), "r");
        REQUIRE(pipe != nullptr);
        char line[256]{};
        REQUIRE(std::fgets(line, sizeof(line), pipe) != nullptr);
        REQUIRE(std::string_view{line}.starts_with("ready"));
    }

    ~Holder() {
        std::error_code error;
        fs::remove(flag, error);
        _pclose(pipe);
    }
};
