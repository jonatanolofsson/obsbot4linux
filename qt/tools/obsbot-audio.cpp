// obsbot-audio — command-line control of the camera's audio path, without the GUI.
//
//   obsbot-audio status    input source, the camera's processing, the mics
//   obsbot-audio measure   save the current settings, then set up for acoustic
//                          measurement (see below)
//   obsbot-audio restore   re-apply the settings `measure` saved
//   obsbot-audio nr on|off      the camera's noise reduction (built-in mic only)
//   obsbot-audio agc on|off     the camera's automatic gain (built-in mic only)
//   obsbot-audio micns on|off   the wireless mics' own noise suppression (both)
//                          each sets one switch, then polls the readback for 3 s
//
// Why it exists: the Vox SE lavalier makes a usable measurement mic — clip it
// at the listening position and sweep the speakers — but only with speech
// processing out of the way: noise suppression eats steady tones. `measure`
// pins the wireless mic as the input (so the camera cannot switch to its
// built-in array mid-sweep) and turns the mics' own noise suppression off.
// Measured on a Tiny 3 next to a laptop mic at ear height, with the mic's
// suppression still ON at the time: within a few dB of the laptop mic from
// 40 Hz to 12.5 kHz, and better above that.
//
// Hardware findings it relies on (Tiny 3 + Vox SE; see ../src/CameraWorker.cpp):
//  * automatic source selection reverts a manual pick, so the source is pinned
//    by turning automatic selection off first;
//  * a sleeping camera's audio path is off, so the camera is woken first;
//  * rc == RM_RET_OK is not proof — every change is read back;
//  * the camera's gain, noise reduction and AGC only process the BUILT-IN
//    array (with the wireless mic as input they answer rc=0 and change
//    nothing) and are stored per input — `status` shows the active input's,
//    and `measure` leaves them alone;
//  * camera noise-reduction strength is SET as a step 1/2/3 but REPORTED as
//    3/5/10; this tool talks in steps (low/medium/high);
//  * the mics' own suppression (cameraSetTWSFuncR) is one setting for both.
//
// The saved settings live in ~/.cache/obsbot-audio.saved.
// Run it while the GUI is closed: two processes on the control channel race.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <thread>

#include <dev/devs.hpp>
#include "ObsbotTwsCompat.h"

static void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

static const char *srcName(int s) {
    switch (s) {
    case Device::DevAudioSourceTypeBuildIn: return "built-in mic array";
    case Device::DevAudioSourceTypeAuxLine: return "aux line in";
    case Device::DevAudioSourceTypeAuxMic: return "aux mic in";
    case Device::DevAudioSourceTypeBluetooth: return "wireless mic";
    case Device::DevAudioSourceTypeUsbC: return "USB-C audio";
    default: return "unknown";
    }
}

// Camera NR strength: reported 3/5/10, set as 1/2/3.
static int nrStep(int reported) { return reported == 3 ? 1 : reported == 5 ? 2 : reported == 10 ? 3 : -1; }
static const char *stepName(int step) {
    return step == 1 ? "low" : step == 2 ? "medium" : step == 3 ? "high" : "unknown";
}

struct State {
    int isAuto = -1, source = -1;
    int nr = -1, nrStep = -1, agc = -1, volume = -1;   // camera processing (active input)
    int micNs = -1, micNsLevel = -1;                    // the mics' own suppression
};

static State read(Device *d) {
    State s;
    Device::AudioSelectAttr sel{};
    if (ObsbotTws::getAudioSelect(d, sel) == RM_RET_OK) s.isAuto = sel.is_auto ? 1 : 0;
    unsigned char src = 0;
    if (ObsbotTws::getSelectedAudioSource(d, src) == RM_RET_OK) s.source = src;
    bool nr = false; int lv = 0;
    if (ObsbotTws::getAudioNoiseReduce(d, nr, lv) == RM_RET_OK) { s.nr = nr; s.nrStep = nrStep(lv); }
    bool agc = false;
    if (ObsbotTws::getAudioAgc(d, agc) == RM_RET_OK) s.agc = agc;
    short vol = 0;
    if (ObsbotTws::getAudioVolume(d, vol) == RM_RET_OK) s.volume = vol;
    Device::DevTWSInfo info{};
    if (ObsbotTws::getInfo(d, info) == RM_RET_OK) {
        // One setting for both mics; read it from whichever slot is online
        // (an empty slot's bytes are stale).
        const int online = d->cameraStatus().tiny.wireless_mic.tx_state & 0x3;
        if (online & 0x1) { s.micNs = info.mic_info.mic1_ns; s.micNsLevel = info.mic1_ns_level; }
        else if (online & 0x2) { s.micNs = info.mic_info.mic2_ns; s.micNsLevel = info.mic2_ns_level; }
    }
    return s;
}

static void print(Device *d, const State &s) {
    std::printf("input:               %s%s\n", s.source < 0 ? "unreported" : srcName(s.source),
                s.isAuto == 1 ? " (automatic selection on)" : s.isAuto == 0 ? " (pinned)" : "");
    std::printf("camera processing%s:\n",
                s.source == Device::DevAudioSourceTypeBluetooth ? " (stored; ignored for the wireless input)" : "");
    if (s.nr < 0) std::printf("  noise reduction:   unreported\n");
    else if (s.nr) std::printf("  noise reduction:   on, %s\n", stepName(s.nrStep));
    else std::printf("  noise reduction:   off\n");
    std::printf("  AGC:               %s\n", s.agc < 0 ? "unreported" : s.agc ? "on" : "off");
    std::printf("  gain:              %d\n", s.volume);
    Device::DevTWSInfo info{};
    if (ObsbotTws::getInfo(d, info) != RM_RET_OK) { std::printf("wireless mics:       unreported\n"); return; }
    std::printf("wireless mics:       online mask %d (bit0 = mic 1, bit1 = mic 2)\n",
                (int)(d->cameraStatus().tiny.wireless_mic.tx_state & 0x3));
    if (s.micNs < 0) std::printf("  noise suppression: no mic online\n");
    else if (s.micNs) std::printf("  noise suppression: on, %s (both mics)\n", stepName(s.micNsLevel));
    else std::printf("  noise suppression: off (both mics)\n");
    std::printf("  mic 1: gain %d, %s, battery %d%%\n", (int)info.mic1_gain,
                info.mic_info.mic1_mute ? "MUTED" : "live", (int)info.mic1_batt_level);
    std::printf("  mic 2: gain %d, %s, battery %d%%\n", (int)info.mic2_gain,
                info.mic_info.mic2_mute ? "MUTED" : "live", (int)info.mic2_batt_level);
}

static std::string statePath() {
    const char *h = std::getenv("HOME");
    return std::string(h ? h : ".") + "/.cache/obsbot-audio.saved";
}

static int check(const char *what, int rc) {
    if (rc != RM_RET_OK) std::fprintf(stderr, "warning: %s rc=%d\n", what, rc);
    return rc;
}

static void apply(Device *d, const State &s) {
    if (s.micNs >= 0) {
        const int lv = s.micNsLevel >= 1 && s.micNsLevel <= 3 ? s.micNsLevel : 2;
        check("mic noise suppression", ObsbotTws::setMicNoiseSuppression(d, s.micNs == 1, lv));
    }
    if (s.isAuto == 0 && s.source >= 0) {
        check("auto source off", ObsbotTws::setAudioSelect(d, false));
        check("set source", ObsbotTws::setAudioSource(d, s.source));
    } else if (s.isAuto == 1) {
        check("auto source on", ObsbotTws::setAudioSelect(d, true));
    }
}

// Readbacks can lag a write by seconds on this camera, so poll.
template <class F> static bool poll(F done) {
    for (int ms = 0; ms <= 3000; ms += 250) {
        if (done()) return true;
        sleepMs(250);
    }
    return false;
}

int main(int argc, char **argv) {
    const std::string cmd = argc > 1 ? argv[1] : "status";
    const bool sw = (cmd == "nr" || cmd == "agc" || cmd == "micns");
    const std::string arg = argc > 2 ? argv[2] : "";
    if ((cmd != "status" && cmd != "measure" && cmd != "restore" && !sw) ||
        (sw && arg != "on" && arg != "off")) {
        std::fprintf(stderr, "usage: obsbot-audio status | measure | restore | nr|agc|micns on|off\n");
        return 2;
    }
    if (!ObsbotTws::audioLinked()) {
        std::fprintf(stderr, "camera-audio entry points not found in libdev\n");
        return 1;
    }
    Devices &devs = Devices::get();
    devs.setEnableMdnsScan(false);
    std::shared_ptr<Device> dev;
    for (int i = 0; i < 60 && !dev; ++i) {
        for (const auto &d : devs.getDevList())
            if (d && !d->devSn().empty()) { dev = d; break; }
        if (!dev) sleepMs(100);
    }
    if (!dev) {
        std::fprintf(stderr, "no OBSBOT camera found\n");
        devs.close();
        return 3;
    }
    Device *d = dev.get();
    if (d->cameraStatus().tiny.dev_status != Device::DevStatusRun) {
        std::printf("camera asleep: waking it\n");
        check("wake", d->cameraSetDevRunStatusR(Device::DevStatusRun));
        sleepMs(1500);
    }

    int rc = 0;
    if (sw) {
        const bool on = (arg == "on");
        const State before = read(d);
        int r;
        if (cmd == "nr")
            r = ObsbotTws::setAudioNoiseReduce(d, on, before.nrStep > 0 ? before.nrStep : 2);
        else if (cmd == "agc")
            r = ObsbotTws::setAudioAgc(d, on);
        else
            r = ObsbotTws::setMicNoiseSuppression(
                d, on, before.micNsLevel >= 1 && before.micNsLevel <= 3 ? before.micNsLevel : 2);
        const bool took = poll([&] {
            const State s = read(d);
            const int v = cmd == "nr" ? s.nr : cmd == "agc" ? s.agc : s.micNs;
            return v == (on ? 1 : 0);
        });
        std::printf("%s %s: rc=%d, %s\n", cmd.c_str(), arg.c_str(), r,
                    took ? "confirmed" : "NOT confirmed after 3 s (the camera ignored it)");
        if (!took && cmd != "micns" && before.source == Device::DevAudioSourceTypeBluetooth)
            std::printf("  the wireless mic is the input: the camera's own processing does not apply to it\n");
        rc = (r == RM_RET_OK && took) ? 0 : 1;
    } else if (cmd == "status") {
        print(d, read(d));
    } else if (cmd == "measure") {
        const State before = read(d);
        std::ofstream(statePath()) << "v2 " << before.isAuto << ' ' << before.source << ' '
                                   << before.micNs << ' ' << before.micNsLevel << '\n';
        std::printf("saved current settings to %s\n", statePath().c_str());
        State m = before;
        m.isAuto = 0;
        m.source = Device::DevAudioSourceTypeBluetooth;
        if (m.micNs >= 0) m.micNs = 0;
        apply(d, m);
        poll([&] { const State s = read(d); return s.source == m.source && (m.micNs < 0 || s.micNs == 0); });
        std::printf("now:\n");
        print(d, read(d));
    } else {
        State s;
        std::string version;
        std::ifstream in(statePath());
        if (!(in >> version >> s.isAuto >> s.source >> s.micNs >> s.micNsLevel) || version != "v2") {
            std::fprintf(stderr, "no usable saved settings at %s (run measure first)\n", statePath().c_str());
            rc = 1;
        } else {
            apply(d, s);
            poll([&] { const State r = read(d); return s.micNs < 0 || r.micNs == s.micNs; });
            std::printf("restored:\n");
            print(d, read(d));
        }
    }
    devs.close();
    return rc;
}
