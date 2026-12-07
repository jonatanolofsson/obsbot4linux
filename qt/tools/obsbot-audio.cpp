// obsbot-audio — command-line control of the camera's audio path, without the GUI.
//
//   obsbot-audio status    source, noise reduction, AGC, volume, wireless mics
//   obsbot-audio measure   save the current settings, then set up for acoustic
//                          measurement: wireless mic pinned as the source (so
//                          the camera cannot switch to its built-in array
//                          mid-sweep), noise reduction and AGC off, volume
//                          100 (see the note on volume below)
//   obsbot-audio restore   re-apply the settings `measure` saved
//
// Why it exists: the Vox SE lavalier makes a usable measurement mic — clip it
// at the listening position and sweep the speakers — but only with the
// camera's speech processing out of the way. Noise reduction eats steady tones
// and AGC rides the level during a sweep. Measured on a Tiny 3 next to a laptop
// mic at ear height: within a few dB of it from 40 Hz to 12.5 kHz, and better
// above that.
//
// It goes through the same ObsbotTws:: wrappers as the Mic page, so the
// hardware findings in ../src/CameraWorker.cpp apply here too:
//  * automatic source selection reverts a manual pick, so `measure` pins the
//    source by turning it off first;
//  * a sleeping camera's audio path is off, so the camera is woken first;
//  * rc == RM_RET_OK is not proof — every change is read back and printed.
//    Observed: setAudioVolume answers rc=0 and the volume reads back 0
//    unchanged on a Tiny 3 + Vox SE, while the mic level is unaffected. It is
//    still saved and restored, but do not rely on it for capture level.
//
// The saved settings live in ~/.cache/obsbot-audio.saved (one line of ints).
// Run it while the GUI is closed: two processes on the control channel race.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <thread>

#include <dev/devs.hpp>
#include "ObsbotTwsCompat.h"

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

struct State {
    int isAuto = -1, source = -1, nr = -1, nrLevel = -1, agc = -1, volume = -1;
};

static State read(Device *d) {
    State s;
    Device::AudioSelectAttr sel{};
    if (ObsbotTws::getAudioSelect(d, sel) == RM_RET_OK) s.isAuto = sel.is_auto ? 1 : 0;
    unsigned char src = 0;
    if (ObsbotTws::getSelectedAudioSource(d, src) == RM_RET_OK) s.source = src;
    bool nr = false; int lv = 0;
    if (ObsbotTws::getAudioNoiseReduce(d, nr, lv) == RM_RET_OK) { s.nr = nr; s.nrLevel = lv; }
    bool agc = false;
    if (ObsbotTws::getAudioAgc(d, agc) == RM_RET_OK) s.agc = agc;
    short vol = 0;
    if (ObsbotTws::getAudioVolume(d, vol) == RM_RET_OK) s.volume = vol;
    return s;
}

static void print(const State &s) {
    std::printf("source:          %s%s\n", s.source < 0 ? "unreported" : srcName(s.source),
                s.isAuto == 1 ? " (automatic selection on)" : s.isAuto == 0 ? " (pinned)" : "");
    std::printf("noise reduction: %s", s.nr < 0 ? "unreported\n" : s.nr ? "on" : "off\n");
    if (s.nr == 1) std::printf(" (level %d)\n", s.nrLevel);
    std::printf("AGC:             %s\n", s.agc < 0 ? "unreported" : s.agc ? "on" : "off");
    std::printf("volume:          %d\n", s.volume);
}

static void printMics(Device *d) {
    Device::DevTWSInfo info{};
    if (ObsbotTws::getInfo(d, info) != RM_RET_OK) { std::printf("wireless mics:   unreported\n"); return; }
    const auto &wm = d->cameraStatus().tiny.wireless_mic;
    std::printf("wireless mics:   online mask %d (bit0 = mic 1, bit1 = mic 2)\n", (int)wm.tx_state);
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
    // With automatic selection on, a manual source pick is accepted and then
    // reverted (hardware finding, see CameraWorker::cmdSetAudioSource): pin first.
    if (s.isAuto == 0 && s.source >= 0) {
        check("auto source off", ObsbotTws::setAudioSelect(d, false));
        check("set source", ObsbotTws::setAudioSource(d, s.source));
    } else if (s.isAuto == 1) {
        check("auto source on", ObsbotTws::setAudioSelect(d, true));
    }
    if (s.nr >= 0) check("noise reduction", ObsbotTws::setAudioNoiseReduce(d, s.nr == 1, s.nrLevel > 0 ? s.nrLevel : 5));
    if (s.agc >= 0) check("agc", ObsbotTws::setAudioAgc(d, s.agc == 1));
    if (s.volume >= 0) check("volume", ObsbotTws::setAudioVolume(d, static_cast<short>(s.volume)));
}

int main(int argc, char **argv) {
    const std::string cmd = argc > 1 ? argv[1] : "status";
    if (cmd != "status" && cmd != "measure" && cmd != "restore") {
        std::fprintf(stderr, "usage: obsbot-audio status|measure|restore\n");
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
        if (!dev) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (!dev) {
        std::fprintf(stderr, "no OBSBOT camera found\n");
        devs.close();
        return 3;
    }
    Device *d = dev.get();
    // Asleep, the camera's audio path is off (and it may ignore settings).
    if (d->cameraStatus().tiny.dev_status != Device::DevStatusRun) {
        std::printf("camera asleep: waking it\n");
        check("wake", d->cameraSetDevRunStatusR(Device::DevStatusRun));
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    }

    int rc = 0;
    if (cmd == "status") {
        print(read(d));
        printMics(d);
    } else if (cmd == "measure") {
        State before = read(d);
        std::ofstream(statePath()) << before.isAuto << ' ' << before.source << ' ' << before.nr << ' '
                                   << before.nrLevel << ' ' << before.agc << ' ' << before.volume << '\n';
        std::printf("saved current settings to %s\n", statePath().c_str());
        State m = before;
        m.isAuto = 0;
        m.source = Device::DevAudioSourceTypeBluetooth;
        m.nr = 0;
        m.agc = 0;
        m.volume = 100;
        apply(d, m);
        std::this_thread::sleep_for(std::chrono::milliseconds(800));
        std::printf("now:\n");
        print(read(d));
    } else {
        State s;
        std::ifstream in(statePath());
        if (!(in >> s.isAuto >> s.source >> s.nr >> s.nrLevel >> s.agc >> s.volume)) {
            std::fprintf(stderr, "no saved settings at %s\n", statePath().c_str());
            rc = 1;
        } else {
            apply(d, s);
            std::this_thread::sleep_for(std::chrono::milliseconds(800));
            std::printf("restored:\n");
            print(read(d));
        }
    }
    devs.close();
    return rc;
}
