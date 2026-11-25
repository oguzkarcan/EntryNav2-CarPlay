// EntryNav2-CarPlay 2-press USB update state machine for the iDrive HMI menu.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Press 1 checks the USB stick read-only and displays what Press 2 will install
// (newer / older / reinstall / finish interrupted update) for 30 s.
// Press 2 (refused during an active phone call or reverse gear) stops CarPlay if running,
// runs the atomic updater, and waits for reboot. Pure header, GCC 4.7.2 compatible.

#ifndef CARPLAY_PLATFORM_UPDATE_FLOW_HPP
#define CARPLAY_PLATFORM_UPDATE_FLOW_HPP

#include "carplay/platform/hold_machine.hpp"
#include "carplay/platform/usb_update.hpp"

namespace carplay {
namespace platform {

class UpdateFlow {
public:
    static const long kConfirmWindowSec = 30L;
    static const long kMessageHoldSec = 15L;
    static const long kStopTimeoutSec = 45L;
    static const long kRebootPromptSec = 60L;

    enum Action {
        kActionNone = 0,
        kActionStartCheck = 1,
        kActionStartInstall = 2,
        kActionStopCarPlay = 3
    };

    struct VehicleState {
        bool carplay_running;
        bool may_restart;  // false during active call or reverse gear

        VehicleState() : carplay_running(false), may_restart(true) {}
        VehicleState(bool cp, bool ok) : carplay_running(cp), may_restart(ok) {}
    };

    UpdateFlow()
        : state_(kIdle),
          text_id_(rhmi::kTextUpdate),
          since_sec_(0L),
          stopped_carplay_(false),
          should_restart_carplay_(false) {}

    Action press(long now_sec, const VehicleState& car) {
        if (state_ == kIdle || state_ == kShowing) {
            enter(kChecking, rhmi::kTextUpdateChecking, now_sec);
            return kActionStartCheck;
        }
        if (state_ == kReady) {
            if (!car.may_restart) {
                enter(kShowing, rhmi::kTextUpdateNotNow, now_sec);
                return kActionNone;
            }
            if (car.carplay_running) {
                enter(kStopping, rhmi::kTextUpdateStopping, now_sec);
                stopped_carplay_ = true;
                return kActionStopCarPlay;
            }
            enter(kInstalling, rhmi::kTextUpdateInstalling, now_sec);
            return kActionStartInstall;
        }
        return kActionNone;
    }

    Action poll(long now_sec, const VehicleState& car) {
        if (state_ == kReady && now_sec - since_sec_ >= kConfirmWindowSec) {
            enter(kIdle, rhmi::kTextUpdate, now_sec);
        } else if (state_ == kShowing && now_sec - since_sec_ >= kMessageHoldSec) {
            enter(kIdle, rhmi::kTextUpdate, now_sec);
        } else if (state_ == kStopping && !car.may_restart) {
            abortUnchanged(rhmi::kTextUpdateNotNow, now_sec);
        } else if (state_ == kStopping && !car.carplay_running) {
            enter(kInstalling, rhmi::kTextUpdateInstalling, now_sec);
            return kActionStartInstall;
        } else if (state_ == kStopping && now_sec - since_sec_ >= kStopTimeoutSec) {
            abortUnchanged(rhmi::kTextUpdateBusy, now_sec);
        } else if (state_ == kRestarting &&
                   text_id_ == rhmi::kTextUpdateRestarting &&
                   now_sec - since_sec_ >= kRebootPromptSec) {
            text_id_ = rhmi::kTextUpdateRestartByHand;
        }
        return kActionNone;
    }

    void helperExited(int exit_code, long now_sec) {
        if (state_ == kChecking) {
            switch (static_cast<UsbUpdateResult>(exit_code)) {
                case kUpdateNewer:
                    enter(kReady, rhmi::kTextUpdateInstall, now_sec);
                    return;
                case kUpdateOlder:
                    enter(kReady, rhmi::kTextUpdateOlder, now_sec);
                    return;
                case kUpdateReinstall:
                    enter(kReady, rhmi::kTextUpdateReinstall, now_sec);
                    return;
                case kUpdatePending:
                    enter(kReady, rhmi::kTextUpdateFinish, now_sec);
                    return;
                default:
                    enter(kShowing, textForCode(exit_code), now_sec);
                    return;
            }
        }
        if (state_ == kInstalling) {
            if (exit_code == static_cast<int>(kUpdateInstalled)) {
                stopped_carplay_ = false;
                enter(kRestarting, rhmi::kTextUpdateRestarting, now_sec);
                return;
            }
            if (exit_code == static_cast<int>(kUpdateIncomplete) || exit_code < 0) {
                stopped_carplay_ = false;
                enter(kShowing, rhmi::kTextUpdateIncomplete, now_sec);
                return;
            }
            abortUnchanged(textForCode(exit_code), now_sec);
        }
    }

    void spawnFailed(long now_sec) {
        if (state_ == kChecking || state_ == kInstalling) {
            abortUnchanged(rhmi::kTextUpdateFailed, now_sec);
        }
    }

    unsigned textId() const { return text_id_; }
    bool isBusy() const { return state_ == kChecking || state_ == kStopping || state_ == kInstalling; }
    bool blocksCarPlayStart() const {
        return state_ == kStopping || state_ == kInstalling || state_ == kRestarting;
    }
    bool takeRestartCarPlay() {
        const bool v = should_restart_carplay_;
        should_restart_carplay_ = false;
        return v;
    }

private:
    enum State {
        kIdle = 0,
        kChecking = 1,
        kReady = 2,
        kStopping = 3,
        kInstalling = 4,
        kShowing = 5,
        kRestarting = 6
    };

    void enter(State st, unsigned tid, long now_sec) {
        state_ = st;
        text_id_ = tid;
        since_sec_ = now_sec;
    }

    void abortUnchanged(unsigned tid, long now_sec) {
        enter(kShowing, tid, now_sec);
        should_restart_carplay_ = stopped_carplay_;
        stopped_carplay_ = false;
    }

    static unsigned textForCode(int code) {
        switch (static_cast<UsbUpdateResult>(code)) {
            case kUpdateUpToDate: return rhmi::kTextUpToDate;
            case kUpdateNoStick: return rhmi::kTextCopyLogsNoStick;
            case kUpdateNoPackage: return rhmi::kTextNoUpdate;
            case kUpdateInvalid: return rhmi::kTextUpdateInvalid;
            case kUpdateIncompatible: return rhmi::kTextUpdateIncompatible;
            case kUpdateBusy: return rhmi::kTextUpdateBusy;
            case kUpdateNotInstalled: return rhmi::kTextUpdateNotOurs;
            case kUpdateIncomplete: return rhmi::kTextUpdateIncomplete;
            default: return rhmi::kTextUpdateFailed;
        }
    }

    State state_;
    unsigned text_id_;
    long since_sec_;
    bool stopped_carplay_;
    bool should_restart_carplay_;
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_UPDATE_FLOW_HPP
