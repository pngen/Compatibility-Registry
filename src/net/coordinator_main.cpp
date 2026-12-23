#include "compat/net.hpp"
#include <charconv>
#include <cstdio>
#include <cstring>
#include <memory>
#include <process.h>
#include <string>

int main(int argc, char** argv) {
    std::uint16_t port = 19731;
    std::string recoverPath;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        bool ok = i + 1 < argc;
        if (ok && a == "--port") {
            const char* v = argv[++i];
            const char* end = v + std::strlen(v);
            const auto r = std::from_chars(v, end, port);
            ok = r.ec == std::errc() && r.ptr == end;
        } else if (ok && a == "--recover") {
            recoverPath = argv[++i];
        } else {
            ok = false;
        }
        if (!ok) {
            std::fprintf(stderr, "usage: compat_coordinator [--port <0-65535>] [--recover <snapshot>]\n");
            return 2;
        }
    }
    std::unique_ptr<compat::CompatibilityRegistry> seed;
    if (!recoverPath.empty()) {
        try {
            seed = compat::CompatibilityRegistry::load(recoverPath);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "coordinator: %s\n", e.what());
            return 1;
        }
        std::printf("coordinator recovered from %s\n", recoverPath.c_str());
    }
    compat::CoordinatorServer server(port, std::move(seed));
    std::string err;
    if (!server.start(err)) {
        std::fprintf(stderr, "coordinator: %s\n", err.c_str());
        return 1;
    }
    std::printf("coordinator listening on port %u pid=%d\n", static_cast<unsigned>(server.port()), static_cast<int>(_getpid()));
    std::fflush(stdout);
    server.run();
    return 0;
}
