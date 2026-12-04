// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// firewall_prime.h -- the Windows Firewall prompt before a linked relaunch (LOBBY_REVIEW F10). Windows asks "allow
// shadps4.exe?" the first time the program opens a network port. If the game window opens that port, the prompt can hide
// behind it while the other player waits. So before a linked relaunch the launcher (the same shadps4.exe) opens the
// match's UDP port itself, with its own window in front, waits until the prompt is answered (a rule for the exe appears)
// or kPrimeWaitS pass, lets the port go and then relaunches. It never adds a rule itself: the only prompt is Windows' own
// (with its UAC step when the account needs one), never silent. Pure decisions here; the Windows calls are in
// launcher_app.cpp. Host test: tests/launcher_test.cpp.
#pragma once

#include <string>

namespace JStars::Launcher::Firewall {

inline constexpr double kPrimeWaitS = 30.0;

// What the launcher could read from Windows Firewall (INetFwPolicy2).
struct Status {
    bool known = false;          // the query worked (false: no COM / not Windows -> decide without it)
    bool enabled = true;         // the firewall is on for a current profile
    bool notifications = true;   // Windows shows "allow this app?" prompts on a current profile
    bool rule = false;           // a rule (allow or block) names this exe: the question was answered before
    bool blocked = false;        // an enabled inbound block rule names this exe (block wins over allow in Windows)
};

// Blocked: a block rule exists. The launcher says so in one message (Back / Try anyway) and never changes the rule.
enum class Decision { Skip, Prime, Blocked };

struct Plan {
    Decision decision = Decision::Skip;
    std::string why;   // for the log
};

// online: the launcher's Online setting. primed_this_run: a prime already ran in this launcher run (used only when the
// status is unknown, so an unreadable firewall never prompts twice).
inline Plan Decide(bool online, const Status& s, bool primed_this_run)
{
    if (!online) return {Decision::Skip, "online is off"};
    if (!s.known) {
        if (primed_this_run) return {Decision::Skip, "firewall unreadable, already primed in this run"};
        return {Decision::Prime, "firewall unreadable: open the port once with the launcher in front"};
    }
    if (s.enabled && s.blocked) return {Decision::Blocked, "a firewall rule blocks this program"};
    if (s.rule) return {Decision::Skip, "a firewall rule for this program exists"};
    if (!s.enabled) return {Decision::Skip, "the firewall is off"};
    if (!s.notifications) return {Decision::Skip, "the firewall shows no prompts (blocked apps stay blocked)"};
    return {Decision::Prime, "no firewall rule yet: let Windows ask now"};
}

// The wait itself: Step() is called every frame with the time and whether a rule for the exe exists now.
class Prime {
public:
    void Start(double now_s) { start_ = now_s, active_ = true, answered_ = false; }
    bool Active() const { return active_; }
    // True when the wait is over (answered, or kPrimeWaitS passed). Afterwards Answered() tells which.
    bool Step(double now_s, bool rule_now)
    {
        if (!active_) return true;
        if (rule_now) answered_ = true;
        if (answered_ || now_s - start_ >= kPrimeWaitS) {
            active_ = false;
            return true;
        }
        return false;
    }
    bool Answered() const { return answered_; }
    double Left(double now_s) const { const double l = kPrimeWaitS - (now_s - start_); return l < 0 ? 0 : l; }

private:
    double start_ = 0;
    bool active_ = false;
    bool answered_ = false;
};

// The launcher's page text while it waits (plain words; the prompt is Windows' own).
inline const char* PromptText()
{
    return "Windows may ask whether J-Stars can use the network. Choose Allow so the other player can reach you. "
           "The match starts right after.";
}

// What to do in Windows (the launcher never changes a rule itself).
inline const char* kFixSteps = "Open 'Allow an app through Windows Firewall', find shadps4.exe and tick Private and "
                               "Public, then try again.";

// The one message before a linked relaunch when a block rule exists. Buttons: Try anyway, Back (default).
inline const char* BlockedTitle() { return "Windows Firewall is blocking J-Stars"; }
inline std::string BlockedText()
{
    return std::string("Windows Firewall is blocking J-Stars, so the other player probably can't reach you. ") + kFixSteps;
}

// The lobby's notice after the player chose Back in the blocked dialog (the game reopens at the lobby; <= 200 bytes).
inline const char* BackReason()
{
    return "The match was not started: Windows Firewall is blocking J-Stars. Allow shadps4.exe (Private and Public) "
           "in 'Allow an app through Windows Firewall', then try again.";
}

// A link that failed with "Could not reach the other player" while a block rule exists: name the firewall as the
// likely cause instead of the join-code / router advice. Other texts are left alone.
inline std::string WithBlockHint(const std::string& text, bool blocked)
{
    static const std::string kReach = "Could not reach the other player.";
    if (!blocked || text.compare(0, kReach.size(), kReach) != 0) return text;
    return kReach + " Windows Firewall is blocking J-Stars on this PC, the likely cause. " + kFixSteps;
}

} // namespace JStars::Launcher::Firewall
