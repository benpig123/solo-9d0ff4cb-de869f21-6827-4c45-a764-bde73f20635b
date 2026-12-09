// Command-line driver for the water-hammer C++ solver core.
//
// Examples:
//   water-hammer-cli full --closure-time 0.5 --compliance 0.5
//   water-hammer-cli first --compliance 0 --duration 0.25 --target 0.5
//   water-hammer-cli continue --state "$STATE" --duration 0.25 --target 0
//   water-hammer-cli continue --state-file state.b64 --duration 1.625 --hold
//
// Each invocation is an independent process; the opaque --state token is the
// only thing carried between runs, which is exactly the process-switch
// requirement of the segmented trial workflow.
#include "waterhammer.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace {

void usage() {
    std::cerr <<
        "usage:\n"
        "  water-hammer-cli full --closure-time <tc> --compliance <C>\n"
        "  water-hammer-cli first --compliance <C> --duration <n/128> "
        "(--target <q> | --hold)\n"
        "  water-hammer-cli continue (--state <token> | --state-file <path> | "
        "--state -)\n"
        "        --duration <n/128> (--target <q> | --hold)\n"
        "  (a full state token is ~171 KiB; prefer --state-file or stdin to "
        "avoid\n"
        "   the per-argument size limit)\n";
}

std::string trimWs(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    size_t b = s.find_last_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    return s.substr(a, b - a + 1);
}

std::string readFile(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw wh::WhError("cannot read state file: " + path);
    std::ostringstream ss;
    ss << f.rdbuf();
    return trimWs(ss.str());
}

std::string readStdin() {
    std::ostringstream ss;
    ss << std::cin.rdbuf();
    return trimWs(ss.str());
}

// Very small argv option parser: --key value, --key=value, and boolean flags.
struct Args {
    std::map<std::string, std::string> kv;
    std::vector<std::string> flags;
    std::string command;
};

Args parseArgs(int argc, char** argv) {
    Args a;
    if (argc >= 2) a.command = argv[1];
    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg.rfind("--", 0) == 0) {
            std::string body = arg.substr(2);
            size_t eq = body.find('=');
            if (eq != std::string::npos) {
                a.kv[body.substr(0, eq)] = body.substr(eq + 1);
            } else if (i + 1 < argc &&
                       (argv[i + 1][0] != '-' || std::string(argv[i + 1]) == "-")) {
                // A bare "-" is accepted as a value (convention: stdin).
                a.kv[body] = argv[++i];
            } else {
                a.flags.push_back(body);
            }
        } else {
            a.flags.push_back(arg);
        }
    }
    return a;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2 || std::string(argv[1]) == "-h" ||
        std::string(argv[1]) == "--help") {
        usage();
        return argc < 2 ? 2 : 0;
    }
    Args args = parseArgs(argc, argv);
    try {
        int status = 200;
        std::string response;

        if (args.command == "version") {
            std::cout << wh::versionString() << "\n";
            return 0;
        }

        if (args.command == "full") {
            whjson::Value req;
            req.type = whjson::Type::Object;
            auto tc = args.kv.find("closure-time");
            if (tc == args.kv.end()) tc = args.kv.find("closure_time");
            auto c = args.kv.find("compliance");
            if (tc == args.kv.end() || c == args.kv.end()) {
                usage();
                return 2;
            }
            req.object["closure_time"] = whjson::Value(tc->second);
            req.object["compliance"] = whjson::Value(c->second);
            response = wh::buildFullResponse(req, status);
        } else if (args.command == "first" || args.command == "continue") {
            whjson::Value req;
            req.type = whjson::Type::Object;
            auto dur = args.kv.find("duration");
            if (dur == args.kv.end()) {
                std::cerr << "error: --duration is required\n";
                usage();
                return 2;
            }
            req.object["duration"] = whjson::Value(dur->second);

            bool hold = false;
            if (std::find(args.flags.begin(), args.flags.end(), "hold") !=
                args.flags.end())
                hold = true;
            auto holdIt = args.kv.find("hold");
            if (holdIt != args.kv.end() &&
                (holdIt->second == "true" || holdIt->second == "1"))
                hold = true;
            if (hold) req.object["hold"] = whjson::Value(true);

            auto target = args.kv.find("target");
            if (target != args.kv.end())
                req.object["target_flow"] = whjson::Value(target->second);

            if (args.command == "first") {
                auto c = args.kv.find("compliance");
                if (c == args.kv.end()) {
                    std::cerr << "error: first segment requires --compliance\n";
                    usage();
                    return 2;
                }
                req.object["compliance"] = whjson::Value(c->second);
            } else {
                std::string token;
                auto state = args.kv.find("state");
                auto stateFile = args.kv.find("state-file");
                if (stateFile != args.kv.end())
                    token = readFile(stateFile->second);
                else if (state != args.kv.end())
                    token = (state->second == "-") ? readStdin()
                                                  : state->second;
                else {
                    std::cerr << "error: continue requires --state, "
                                 "--state-file, or --state - (stdin)\n";
                    usage();
                    return 2;
                }
                req.object["state"] = whjson::Value(token);
            }
            response = wh::buildSegmentResponse(req, status);
        } else {
            std::cerr << "unknown command: " << args.command << "\n";
            usage();
            return 2;
        }

        std::cout << response << "\n";
        return status == 200 ? 0 : 1;
    } catch (const wh::WhError& e) {
        std::cerr << "error (" << e.http_status << "): " << e.message << "\n";
        return e.http_status >= 400 && e.http_status < 500 ? 1 : 3;
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 3;
    }
}
