// chora-cli: the simulator without Python, a display or a network.

#include "chora/core/error.h"
#include "chora/core/state.h"
#include "chora/core/version.h"
#include "shell/kernel_cli.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

int usage() {
    std::fputs("usage: chora-cli version | selftest | validate-model <path> | run-sweep <path> [--threads N] | analyze-csr <path> [--viewport-out PATH]\n", stderr);
    return 2;
}

int selftest() {
    chora::Layout layout;
    const int x = layout.add("x", 100);
    chora::Cells cells(layout.size());
    for (std::size_t i = 0; i < layout[x].count; ++i) cells[layout[x].offset + i] = static_cast<double>(i) / 7.0;
    const std::string got = chora::hex(chora::stateSha256(cells));
    std::printf("%s\n", got.c_str());
    return got == "7ceb3a85e315c8abf15213c8ad6a9e72c092797449f3750acbf1383d6962d91a" ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    const std::vector<std::string> args(argv + 1, argv + argc);
    try {
        if (args.size() == 1 && args[0] == "version") return std::puts(chora::engineVersion().c_str()) < 0;
        if (args.size() == 1 && args[0] == "selftest") return selftest();
        if (!args.empty() && args[0] == "validate-model") return chora::shell::cmd_validate_model(args, argv[0]);
        if (!args.empty() && args[0] == "run-sweep") return chora::shell::cmd_run_sweep(args, argv[0]);
        if (!args.empty() && args[0] == "analyze-csr") return chora::shell::cmd_analyze_csr(args, argv[0]);
        return usage();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
