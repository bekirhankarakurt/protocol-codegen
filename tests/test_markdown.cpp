#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "check.hpp"
#include "emit.hpp"
#include "navbus.hpp"
#include "schema.hpp"
#include "tlink.hpp"

namespace {

pcg::Schema load_example(const std::string& name) {
    std::ifstream in(std::string(PCG_SOURCE_DIR) + "/examples/" + name, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open " + name);
    std::ostringstream text;
    text << in.rdbuf();
    return pcg::parse_schema(text.str());
}

/// Schema with one message whose fields are `fields_json`, plus optional top-level extras.
pcg::Schema schema_with(const std::string& fields_json, const std::string& extra = "") {
    return pcg::parse_schema(R"({"name": "demo", "version": 1, "sync": 1, "udp_port": 9000)" + extra +
                             R"(, "messages": [{"name": "Msg", "id": 258, "fields": [)" + fields_json + "]}]}");
}

bool contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

/// Number of cell separators in a line, ignoring escaped pipes.
std::size_t count_pipes(const std::string& line) {
    std::size_t pipes = 0;
    for (std::size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '\\') {
            ++i;
        } else if (line[i] == '|') {
            ++pipes;
        }
    }
    return pipes;
}

/// Every row of every table must have as many cells as the table's header.
void check_tables(const std::string& document) {
    std::istringstream lines(document);
    std::string line;
    std::size_t expected = 0;
    std::size_t rows = 0;
    while (std::getline(lines, line)) {
        if (line.empty() || line[0] != '|') {
            CHECK_EQ(count_pipes(line), 0U);
            expected = 0;
            continue;
        }
        if (expected == 0) expected = count_pipes(line);
        CHECK_EQ(count_pipes(line), expected);
        ++rows;
    }
    CHECK(rows > 0);
}

/// Encodes a message in which only `member` is non-zero and checks that the generated
/// serializer places it exactly where the schema model, and so the document, says.
template <typename M, typename T, typename Writer>
void check_position(const pcg::Schema& schema, T M::*member, const std::string& name) {
    M message{};
    std::memset(&(message.*member), 1, sizeof(T));
    std::vector<std::uint8_t> wire(M::kWireSize);
    Writer writer(wire.data(), wire.size());
    (void)message.encode(writer);
    CHECK_EQ(writer.size(), wire.size());

    bool found = false;
    for (const pcg::Message& m : schema.messages) {
        if (m.name != M::kName) continue;
        for (const pcg::Field& f : m.fields) {
            if (f.name != name) continue;
            found = true;
            for (std::size_t i = 0; i < wire.size(); ++i) {
                const bool inside = i >= f.offset && i < f.offset + f.wire_size;
                CHECK_EQ(wire[i] != 0U, inside);
            }
        }
    }
    CHECK(found);
}

template <typename M, typename T>
void check_tlink(const pcg::Schema& schema, T M::*member, const std::string& name) {
    check_position<M, T, tlink::Writer>(schema, member, name);
}

template <typename M, typename T>
void check_navbus(const pcg::Schema& schema, T M::*member, const std::string& name) {
    check_position<M, T, navbus::Writer>(schema, member, name);
}

std::uint32_t reflect(std::uint32_t value, unsigned bits) {
    std::uint32_t result = 0;
    for (unsigned i = 0; i < bits; ++i) {
        if (((value >> i) & 1U) != 0U) result |= 1U << (bits - 1U - i);
    }
    return result;
}

/// Textbook CRC driven only by the documented parameters.
std::uint32_t crc_from_spec(const pcg::CrcSpec& spec, const std::vector<std::uint8_t>& data) {
    const std::uint32_t top = 1U << (spec.width - 1U);
    const std::uint32_t mask = top | (top - 1U);
    std::uint32_t crc = spec.init;
    for (const std::uint8_t byte : data) {
        const std::uint32_t input = spec.reflected ? reflect(byte, 8) : byte;
        crc ^= input << (spec.width - 8U);
        for (int bit = 0; bit < 8; ++bit) {
            crc = ((crc & top) != 0U ? (crc << 1U) ^ spec.poly : crc << 1U) & mask;
        }
    }
    return (spec.reflected ? reflect(crc, spec.width) : crc) ^ spec.xor_out;
}

}  // namespace

TEST(escapes_markdown_special_characters) {
    CHECK_EQ(pcg::escape_markdown(""), "");
    CHECK_EQ(pcg::escape_markdown("Degrees times 1e7."), "Degrees times 1e7.");
    CHECK_EQ(pcg::escape_markdown("a|b"), "a\\|b");
    CHECK_EQ(pcg::escape_markdown("a\\|b"), "a\\\\\\|b");
    CHECK_EQ(pcg::escape_markdown("*x* _y_ `z`"), "\\*x\\* \\_y\\_ \\`z\\`");
    CHECK_EQ(pcg::escape_markdown("<b>&amp;[l](u)"), "\\<b\\>\\&amp;\\[l\\]\\(u\\)");
    CHECK_EQ(pcg::escape_markdown("5 \xC2\xB0"), "5 \xC2\xB0");
}

TEST(escape_keeps_text_on_one_line) {
    CHECK_EQ(pcg::escape_markdown("a\nb"), "a b");
    CHECK_EQ(pcg::escape_markdown("a\r\nb"), "a b");
    CHECK_EQ(pcg::escape_markdown("a\rb\tc"), "a b c");
    CHECK_EQ(pcg::escape_markdown(std::string_view("a\0b", 3)), "a b");
}

TEST(escape_neutralises_block_markers) {
    CHECK_EQ(pcg::escape_markdown("- item"), "\\- item");
    CHECK_EQ(pcg::escape_markdown("+ item"), "\\+ item");
    CHECK_EQ(pcg::escape_markdown("12. item"), "12\\. item");
    CHECK_EQ(pcg::escape_markdown("1) item"), "1\\) item");
    CHECK_EQ(pcg::escape_markdown("    # code"), "\\# code");
    CHECK_EQ(pcg::escape_markdown("a - b + 1.5"), "a - b + 1.5");
}

TEST(hostile_text_cannot_break_the_document) {
    pcg::Schema s = schema_with(R"({"name": "a", "type": "uint8"})");
    s.title = "T | x\n# y";
    s.messages[0].doc = "| a | b |\n\n## Fake";
    s.messages[0].fields[0].doc = "low | high\r\n| 9 | 9 |";
    const std::string md = pcg::emit_markdown(s, "x|y.json");
    check_tables(md);
    CHECK(contains(md, "# T \\| x \\# y interface control document\n"));
    CHECK(contains(md, "Generated by protocol-codegen from x\\|y.json. Do not edit."));
    CHECK(contains(md, "low \\| high \\| 9 \\| 9 \\| |\n"));
    CHECK(!contains(md, "\n## Fake"));
}

TEST(documents_overview_and_frame) {
    const std::string md = pcg::emit_markdown(load_example("telemetry_link.json"), "telemetry_link.json");
    check_tables(md);
    CHECK(contains(md, "# Telemetry Link interface control document\n"));
    CHECK(contains(md, "from telemetry\\_link.json. Do not edit."));
    CHECK(contains(md, "| Protocol version | 2 |\n"));
    CHECK(contains(md, "| Sync byte | 0xA5 |\n"));
    CHECK(contains(md, "| UDP port | 47001 |\n"));
    CHECK(contains(md, "| Largest frame | 39 bytes |\n"));
    CHECK(contains(md, "| 1 | 1 | Version | - | 1 to 2, and not older than the message's \"since\" version |\n"));
    CHECK(contains(md, "| 2 | 2 | Message ID | little |"));
    CHECK(contains(md, "| 6 + n | 2 | CRC | little |"));
    CHECK(contains(md, "| 20 | 0x0014 | [`BatteryStatus`](#message-20-batterystatus) | 2 | 13 | 21 | "
                       "Added in protocol version 2. |\n"));
}

TEST(documents_fields) {
    const std::string md = pcg::emit_markdown(load_example("telemetry_link.json"), "t.json");
    CHECK(contains(md, "### Message 1: `Heartbeat`\n\nPeriodic liveness beacon.\n\n"));
    CHECK(contains(md, "| 0 | 6 | 4 | `uptime_ms` | `uint32` | little | Milliseconds since boot. |\n"));
    CHECK(contains(md, "| 4 | 10 | 1 | `mode` | [`Mode`](#enum-mode) | - |  |\n"));
    CHECK(contains(md, "| 5 | 11 | 1 | `armed` | `bool` | - |  |\n"));
    CHECK(contains(md, "| 6 | 12 | 8 | `callsign` | `char[8]` | - | NUL-padded vehicle identifier. |\n"));
    CHECK(contains(md, "| 12 | 18 | 12 (3 x 4) | `rate_dps` | `float32[3]` | little |"));
}

TEST(documents_enum_arrays_and_endianness_override) {
    const std::string md = pcg::emit_markdown(load_example("nav_bus.json"), "n.json");
    check_tables(md);
    CHECK(contains(md, "| 5 | 11 | 2 | `health` | [`Health[2]`](#enum-health) | - |  |\n"));
    CHECK(contains(md, "| 4 | 10 | 8 | `latitude_deg` | `float64` | big |  |\n"));
    CHECK(contains(md, "| 0 | 6 | 4 (2 x 2) | `raw` | `uint16[2]` | little |  |\n"));
    CHECK(contains(md, "| 2 | 2 | Message ID | big |"));
    CHECK(contains(md, "| 1 | 1 | Version | - | Always 1 |\n"));
}

TEST(documents_enum_values) {
    const std::string md = pcg::emit_markdown(
        schema_with(R"({"name": "a", "type": "color[2]"})",
                    R"(, "enums": [{"name": "Color", "type": "uint8", "values": {"RED": 7}},
                                   {"name": "color", "type": "int16", "values": {"LOW": -2, "HIGH": 300}}])"),
        "x.json");
    CHECK(contains(md, "### Enum `color`\n\nEncoded as `int16`; receivers reject any other value.\n"));
    CHECK(contains(md, "| 7 | 0x07 | `RED` |\n"));
    CHECK(contains(md, "| -2 | 0xFFFE | `LOW` |\n| 300 | 0x012C | `HIGH` |\n"));
    // The second heading with the same slug gets a numbered anchor.
    CHECK(contains(md, "| 0 | 6 | 4 (2 x 2) | `a` | [`color[2]`](#enum-color-1) | little |  |\n"));
}

TEST(omits_enum_section_without_enums) {
    const std::string md = pcg::emit_markdown(schema_with(R"({"name": "a", "type": "uint8[1]"})"), "x.json");
    CHECK(!contains(md, "## Enums"));
    CHECK(contains(md, "| 0 | 6 | 1 | `a` | `uint8[1]` | - |  |\n"));
    CHECK(contains(md, "| 258 | 0x0102 | [`Msg`](#message-258-msg) |"));
}

TEST(documents_message_without_payload) {
    // parse_schema rejects empty messages; the generator still has to cope with the model.
    pcg::Schema s = schema_with(R"({"name": "a", "type": "uint8"})");
    s.messages[0].fields.clear();
    s.messages[0].wire_size = 0;
    const std::string md = pcg::emit_markdown(s, "x.json");
    check_tables(md);
    CHECK(contains(md, "### Message 258: `Msg`\n\nThis message has no payload.\n\n"));
    CHECK(contains(md, "| 1 | 0 | 8 |  |\n"));
}

TEST(offsets_match_generated_serializer) {
    const pcg::Schema t = load_example("telemetry_link.json");
    check_tlink(t, &tlink::Heartbeat::uptime_ms, "uptime_ms");
    check_tlink(t, &tlink::Heartbeat::mode, "mode");
    check_tlink(t, &tlink::Heartbeat::armed, "armed");
    check_tlink(t, &tlink::Heartbeat::callsign, "callsign");
    check_tlink(t, &tlink::GpsFix::timestamp_us, "timestamp_us");
    check_tlink(t, &tlink::GpsFix::latitude_e7, "latitude_e7");
    check_tlink(t, &tlink::GpsFix::longitude_e7, "longitude_e7");
    check_tlink(t, &tlink::GpsFix::altitude_mm, "altitude_mm");
    check_tlink(t, &tlink::GpsFix::speed_cm_s, "speed_cm_s");
    check_tlink(t, &tlink::GpsFix::satellites, "satellites");
    check_tlink(t, &tlink::GpsFix::hdop, "hdop");
    check_tlink(t, &tlink::Command::command, "command");
    check_tlink(t, &tlink::Command::target, "target");
    check_tlink(t, &tlink::Command::params, "params");
    const pcg::Schema n = load_example("nav_bus.json");
    check_navbus(n, &navbus::TrackStatus::track_id, "track_id");
    check_navbus(n, &navbus::TrackStatus::state, "state");
    check_navbus(n, &navbus::TrackStatus::health, "health");
    check_navbus(n, &navbus::TrackStatus::quality, "quality");
    check_navbus(n, &navbus::TrackStatus::confirmed, "confirmed");
    check_navbus(n, &navbus::LegacySensor::raw, "raw");
    check_navbus(n, &navbus::LegacySensor::offset, "offset");
}

TEST(crc_parameters_match_generated_checksum) {
    const std::vector<std::uint8_t> digits = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    const pcg::CrcSpec& crc16 = pcg::crc_spec(pcg::CrcKind::Crc16);
    const pcg::CrcSpec& crc32 = pcg::crc_spec(pcg::CrcKind::Crc32);
    CHECK_EQ(crc_from_spec(crc16, digits), crc16.check);
    CHECK_EQ(crc_from_spec(crc32, digits), crc32.check);
    CHECK_EQ(tlink::frame_crc(digits.data(), digits.size()), crc16.check);
    CHECK_EQ(navbus::frame_crc(digits.data(), digits.size()), crc32.check);
    const std::string md16 = pcg::emit_markdown(load_example("telemetry_link.json"), "t.json");
    CHECK(contains(md16, "| Polynomial | 0x1021 |\n| Initial value | 0xFFFF |\n| Input reflected | no |\n"));
    CHECK(contains(md16, "| Final XOR | 0x0000 |\n| Check value for \"123456789\" | 0x29B1 |\n"));
    const std::string md32 = pcg::emit_markdown(load_example("nav_bus.json"), "n.json");
    CHECK(contains(md32, "| Polynomial | 0x04C11DB7 |\n| Initial value | 0xFFFFFFFF |\n| Input reflected | yes |\n"));
    CHECK(contains(md32, "| Final XOR | 0xFFFFFFFF |\n| Check value for \"123456789\" | 0xCBF43926 |\n"));
}

int main() { return test::run_all(); }
