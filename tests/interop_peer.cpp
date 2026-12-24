// C++ side of the cross-language test; driven by test_python_codec.py.
//
//   interop_peer samples   prints one "<schema> <hex frame>" line per sample message
//   interop_peer echo      reads such lines and prints "<status> <consumed> <hex>", where
//                          <hex> is the decoded message encoded again ("-" on failure)

#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <variant>
#include <vector>

#include "navbus.hpp"
#include "tlink.hpp"

namespace {

using Bytes = std::vector<std::uint8_t>;

std::string to_hex(const Bytes& bytes) {
    constexpr char kDigits[] = "0123456789abcdef";
    std::string text;
    for (const std::uint8_t byte : bytes) {
        text += kDigits[byte >> 4U];
        text += kDigits[byte & 0xFU];
    }
    return text;
}

bool from_hex(const std::string& text, Bytes& out) {
    const std::string digits = "0123456789abcdef";
    if (text.size() % 2 != 0) return false;
    out.clear();
    for (std::size_t i = 0; i < text.size(); i += 2) {
        const std::size_t high = digits.find(text[i]);
        const std::size_t low = digits.find(text[i + 1]);
        if (high == std::string::npos || low == std::string::npos) return false;
        out.push_back(static_cast<std::uint8_t>(high * 16U + low));
    }
    return true;
}

template <typename M>
bool print_tlink(const M& message) {
    Bytes frame;
    if (tlink::encode_frame(message, frame) != tlink::Status::Ok) return false;
    std::cout << "tlink " << to_hex(frame) << '\n';
    return true;
}

template <typename M>
bool print_navbus(const M& message) {
    Bytes frame;
    if (navbus::encode_frame(message, frame) != navbus::Status::Ok) return false;
    std::cout << "navbus " << to_hex(frame) << '\n';
    return true;
}

/// Values and order must match SAMPLES in test_python_codec.py.
bool print_samples() {
    tlink::Heartbeat heartbeat;
    heartbeat.uptime_ms = 0xDEADBEEFU;
    heartbeat.mode = tlink::Mode::FAULT;
    heartbeat.armed = true;
    std::memcpy(heartbeat.callsign.data(), "ABC\0DEFG", 8);

    tlink::Attitude attitude;
    attitude.roll_rad = -0.5F;
    attitude.pitch_rad = 0.1F;
    attitude.yaw_rad = -0.0F;
    attitude.rate_dps = {1.5F, -2.25F, 1024.0F};

    tlink::GpsFix fix;
    fix.timestamp_us = 0xFEDCBA9876543210ULL;
    fix.latitude_e7 = -900000000;
    fix.longitude_e7 = 1800000000;
    fix.altitude_mm = INT32_MIN;
    fix.speed_cm_s = 65535;
    fix.satellites = 254;
    fix.hdop = 0.1;

    tlink::ImuSample imu;
    imu.accel_mg = {INT16_MIN, 0, INT16_MAX};
    imu.gyro_mdps = {-1, 1, 2};
    imu.temperature_cdeg = -4000;

    tlink::Command command;
    command.command = tlink::CommandId::REBOOT;
    command.target = 7;
    command.params = {1.0F, 2.0F, 3.0F, 4.0F};

    tlink::CommandAck ack;
    ack.command = tlink::CommandId::CALIBRATE;
    ack.result = tlink::CommandResult::UNSUPPORTED;
    ack.info = 9;

    tlink::BatteryStatus battery;
    battery.cell_mv = {4200, 4199, 4198, 4197};
    battery.current_ma = -2;
    battery.remaining_pct = 100;

    navbus::PositionReport position;
    position.track_id = 0x01020304U;
    position.latitude_deg = 39.925;
    position.longitude_deg = 32.8369;
    position.altitude_m = 850.5F;

    navbus::TrackStatus track;
    track.track_id = 77;
    track.state = navbus::TrackState::COASTING;
    track.health = {navbus::Health::DEGRADED, navbus::Health::GOOD};
    track.quality = 200;
    track.confirmed = {true, false};

    navbus::LegacySensor legacy;
    legacy.raw = {0x1234, 0xABCD};
    legacy.offset = INT64_MIN;

    return print_tlink(heartbeat) && print_tlink(attitude) && print_tlink(fix) && print_tlink(imu) &&
           print_tlink(command) && print_tlink(ack) && print_tlink(battery) && print_navbus(position) &&
           print_navbus(track) && print_navbus(legacy);
}

void print_verdict(const char* status, std::size_t consumed, const Bytes& again) {
    std::cout << status << ' ' << consumed << ' ' << (again.empty() ? "-" : to_hex(again)) << '\n';
}

void echo_tlink(const Bytes& frame) {
    tlink::Message message;
    std::size_t consumed = 0;
    Bytes again;
    tlink::Status status = tlink::decode_frame(frame.data(), frame.size(), message, &consumed);
    if (status == tlink::Status::Ok) {
        status = std::visit([&](const auto& m) { return tlink::encode_frame(m, again, frame[1]); }, message);
    }
    print_verdict(tlink::to_string(status), consumed, again);
}

void echo_navbus(const Bytes& frame) {
    navbus::Message message;
    std::size_t consumed = 0;
    Bytes again;
    navbus::Status status = navbus::decode_frame(frame.data(), frame.size(), message, &consumed);
    if (status == navbus::Status::Ok) {
        status = std::visit([&](const auto& m) { return navbus::encode_frame(m, again, frame[1]); }, message);
    }
    print_verdict(navbus::to_string(status), consumed, again);
}

bool echo() {
    std::string line;
    Bytes frame;
    while (std::getline(std::cin, line)) {
        const std::size_t space = line.find(' ');
        if (space == std::string::npos || !from_hex(line.substr(space + 1), frame)) return false;
        const std::string schema = line.substr(0, space);
        if (schema == "tlink") {
            echo_tlink(frame);
        } else if (schema == "navbus") {
            echo_navbus(frame);
        } else {
            return false;
        }
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string mode = argc == 2 ? argv[1] : "";
    if (mode == "samples") return print_samples() ? 0 : 1;
    if (mode == "echo") return echo() ? 0 : 1;
    std::cerr << "usage: interop_peer samples|echo\n";
    return 2;
}
