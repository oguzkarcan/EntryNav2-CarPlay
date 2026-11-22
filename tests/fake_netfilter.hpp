// Host test double for carplay::platform::FirewallExecOps: a tiny in-memory model of one
// ip6tables/iptables table (filter) that understands -N/-F/-X/-A/-I/-D/-S/-P. It lets tests
// verify the final rule set (BMW rules untouched, exactly one jump per chain, our chains gone after
// teardown) instead of only the command strings.

#ifndef CARPLAY_TESTS_FAKE_NETFILTER_HPP
#define CARPLAY_TESTS_FAKE_NETFILTER_HPP

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#include <map>
#include <set>
#include <string>
#include <vector>

#include "carplay/platform/wired_firewall.hpp"

namespace fake_netfilter {

class FakeNetfilter : public carplay::platform::FirewallExecOps {
public:
    struct Child {
        std::vector<std::string> argv;
        int exit_code;
        std::string output;
        int polls_left;
        bool hang;  // never exits (until terminated, if terminate_kills)
        bool terminated;
    };

    std::map<std::string, std::vector<std::string> > chains;  // chain -> rule specs
    std::map<std::string, std::string> policies;
    std::vector<std::string> log;          // every spawned command line (argv[1..] joined)
    std::vector<std::string> policy_changes;
    std::map<std::string, int> fail_counts;  // command line -> number of forced failures left
    int forced_exit_code;
    std::set<std::string> hang_commands;     // command lines that never exit
    bool terminate_kills;                    // SIGTERM ends a hung child (exit 143)
    bool spawn_fails;
    int polls_per_command;
    int terminate_calls;
    int releases;
    int64_t next_pid;
    std::map<int64_t, Child> children;

    FakeNetfilter()
        : forced_exit_code(4),
          terminate_kills(true),
          spawn_fails(false),
          polls_per_command(1),
          terminate_calls(0),
          releases(0),
          next_pid(5000) {
        chains["INPUT"];
        chains["FORWARD"];
        chains["OUTPUT"];
        policies["INPUT"] = "DROP";
        policies["FORWARD"] = "DROP";
        policies["OUTPUT"] = "DROP";
    }

    /// HU_ENTRYNAV2 visit-7 ip6tables state (rule specs abbreviated).
    void loadBmwVisit7() {
        const char* const user[] = {"ECALLINPUT", "ECALLOUTPUT", "INPUTFILTER", "OUTPUTFILTER",
                                    "UDPNMINPUT", "UDPNMOUTPUT"};
        for (size_t i = 0; i < sizeof(user) / sizeof(user[0]); ++i) {
            chains[user[i]];
        }
        chains["INPUT"].push_back("-j ECALLINPUT");
        chains["INPUT"].push_back("-j UDPNMINPUT");
        chains["INPUT"].push_back("-j INPUTFILTER");
        chains["INPUT"].push_back("-i lo -j ACCEPT");
        chains["OUTPUT"].push_back("-j ECALLOUTPUT");
        chains["OUTPUT"].push_back("-j UDPNMOUTPUT");
        chains["OUTPUT"].push_back("-j OUTPUTFILTER");
        chains["OUTPUT"].push_back("-o lo -j ACCEPT");
    }

    static bool isBuiltin(const std::string& c) {
        return c == "INPUT" || c == "FORWARD" || c == "OUTPUT";
    }

    static std::string join(const std::vector<std::string>& v, size_t from) {
        std::string out;
        for (size_t i = from; i < v.size(); ++i) {
            if (!out.empty()) {
                out += ' ';
            }
            out += v[i];
        }
        return out;
    }

    std::string dumpS() const {
        std::string out;
        static const char* const kBuiltins[] = {"INPUT", "FORWARD", "OUTPUT"};
        for (size_t i = 0; i < 3U; ++i) {
            out += std::string("-P ") + kBuiltins[i] + " " + policies.find(kBuiltins[i])->second +
                   "\n";
        }
        for (std::map<std::string, std::vector<std::string> >::const_iterator it = chains.begin();
             it != chains.end(); ++it) {
            if (!isBuiltin(it->first)) {
                out += "-N " + it->first + "\n";
            }
        }
        for (std::map<std::string, std::vector<std::string> >::const_iterator it = chains.begin();
             it != chains.end(); ++it) {
            for (size_t r = 0; r < it->second.size(); ++r) {
                out += "-A " + it->first + " " + it->second[r] + "\n";
            }
        }
        return out;
    }

    bool referenced(const std::string& chain) const {
        const std::string jump = "-j " + chain;
        for (std::map<std::string, std::vector<std::string> >::const_iterator it = chains.begin();
             it != chains.end(); ++it) {
            for (size_t r = 0; r < it->second.size(); ++r) {
                const std::string& rule = it->second[r];
                if (rule.size() >= jump.size() &&
                    rule.compare(rule.size() - jump.size(), jump.size(), jump) == 0) {
                    return true;
                }
            }
        }
        return false;
    }

    size_t countRule(const std::string& chain, const std::string& spec) const {
        std::map<std::string, std::vector<std::string> >::const_iterator it = chains.find(chain);
        if (it == chains.end()) {
            return 0U;
        }
        size_t n = 0U;
        for (size_t r = 0; r < it->second.size(); ++r) {
            n += it->second[r] == spec ? 1U : 0U;
        }
        return n;
    }

    /// Executes argv[1..] against the model; returns the exit code.
    int apply(const std::vector<std::string>& argv, std::string& output) {
        if (argv.size() < 2U) {
            return 2;
        }
        const std::string& op = argv[1];
        const std::string chain = argv.size() > 2U ? argv[2] : std::string();
        std::map<std::string, std::vector<std::string> >::iterator it = chains.find(chain);
        if (op == "-S") {
            output = dumpS();
            return 0;
        }
        if (op == "-P") {
            policy_changes.push_back(join(argv, 1));
            return 0;
        }
        if (op == "-N") {
            if (it != chains.end()) {
                output = "Chain already exists.";
                return 1;
            }
            chains[chain];
            return 0;
        }
        if (it == chains.end()) {
            output = "No chain/target/match by that name.";
            return 1;
        }
        if (op == "-F") {
            it->second.clear();
            return 0;
        }
        if (op == "-X") {
            if (isBuiltin(chain) || !it->second.empty() || referenced(chain)) {
                return 1;
            }
            chains.erase(it);
            return 0;
        }
        if (op == "-A" || op == "-I" || op == "-D") {
            size_t spec_from = 3U;
            size_t pos = 0U;
            if (op == "-I" && argv.size() > 3U && argv[3].find_first_not_of("0123456789") ==
                                                       std::string::npos) {
                pos = static_cast<size_t>(atoi(argv[3].c_str()));
                spec_from = 4U;
            }
            const std::string spec = join(argv, spec_from);
            const size_t j = spec.rfind("-j ");
            if (j != std::string::npos) {
                const std::string target = spec.substr(j + 3U);
                if (target != "ACCEPT" && target != "DROP" && chains.find(target) == chains.end()) {
                    output = "Couldn't load target";
                    return 2;
                }
            }
            std::vector<std::string>& rules = it->second;
            if (op == "-A") {
                rules.push_back(spec);
            } else if (op == "-I") {
                const size_t at = pos == 0U ? 0U : pos - 1U;
                if (at > rules.size()) {
                    return 1;
                }
                rules.insert(rules.begin() + static_cast<std::ptrdiff_t>(at), spec);
            } else {
                for (size_t r = 0; r < rules.size(); ++r) {
                    if (rules[r] == spec) {
                        rules.erase(rules.begin() + static_cast<std::ptrdiff_t>(r));
                        return 0;
                    }
                }
                output = "Bad rule (does a matching rule exist in that chain?).";
                return 1;
            }
            return 0;
        }
        return 2;
    }

    virtual bool spawn(const std::vector<std::string>& argv, int64_t& pid_out, int& fd_out,
                       std::string& error_out) {
        if (spawn_fails) {
            error_out = "fake fork failure";
            return false;
        }
        const std::string line = join(argv, 1);
        log.push_back(line);
        Child c;
        c.argv = argv;
        c.polls_left = polls_per_command;
        c.hang = hang_commands.count(line) != 0U;
        c.terminated = false;
        std::map<std::string, int>::iterator f = fail_counts.find(line);
        if (f != fail_counts.end() && f->second > 0) {
            --f->second;
            c.exit_code = forced_exit_code;
            c.output = "Another app is currently holding the xtables lock.";
        } else if (!c.hang) {
            c.exit_code = apply(argv, c.output);
        } else {
            c.exit_code = 0;
        }
        pid_out = next_pid++;
        fd_out = -1;
        children[pid_out] = c;
        return true;
    }

    virtual bool poll(int64_t pid, int /*fd*/, bool& exited_out, int& exit_code_out,
                      std::string& output_inout, std::string& /*error_out*/) {
        exited_out = false;
        std::map<int64_t, Child>::iterator it = children.find(pid);
        if (it == children.end()) {
            return false;
        }
        Child& c = it->second;
        if (c.hang && !(c.terminated && terminate_kills)) {
            return true;
        }
        if (c.hang) {
            exited_out = true;
            exit_code_out = 128 + 15;
            return true;
        }
        if (--c.polls_left > 0) {
            return true;
        }
        exited_out = true;
        exit_code_out = c.exit_code;
        output_inout += c.output;
        return true;
    }

    virtual void terminate(int64_t pid) {
        ++terminate_calls;
        std::map<int64_t, Child>::iterator it = children.find(pid);
        if (it != children.end()) {
            it->second.terminated = true;
        }
    }

    virtual bool release(int64_t pid, int& fd_inout) {
        ++releases;
        fd_inout = -1;
        std::map<int64_t, Child>::iterator it = children.find(pid);
        if (it == children.end()) {
            return true;
        }
        if (it->second.hang && !(it->second.terminated && terminate_kills)) {
            return false;  // still running: caller keeps it as an orphan
        }
        children.erase(it);
        return true;
    }

    size_t countLog(const std::string& line) const {
        size_t n = 0U;
        for (size_t i = 0; i < log.size(); ++i) {
            n += log[i] == line ? 1U : 0U;
        }
        return n;
    }
};

}  // namespace fake_netfilter

#endif  // CARPLAY_TESTS_FAKE_NETFILTER_HPP
