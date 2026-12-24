#include <algorithm>
#include <cctype>
#include <locale>
#include <sstream>

#include "emit.hpp"

namespace pcg {

namespace {

struct HeaderField {
    const char* name;
    std::size_t size;
};

constexpr HeaderField kHeaderFields[] = {
    {"Sync", 1}, {"Version", 1}, {"Message ID", 2}, {"Payload length", 2}};

constexpr std::size_t header_fields_size() {
    std::size_t total = 0;
    for (const HeaderField& f : kHeaderFields) total += f.size;
    return total;
}
static_assert(header_fields_size() == kHeaderSize, "documented header must match the frame header");

/// Fixed-width hexadecimal; negative values appear in two's complement, as on the wire.
std::string hex(std::uint64_t value, std::size_t bytes) {
    constexpr char kDigits[] = "0123456789ABCDEF";
    std::string text(bytes * 2, '0');
    for (std::size_t i = text.size(); i > 0; --i) {
        text[i - 1] = kDigits[value & 0xFU];
        value >>= 4U;
    }
    return "0x" + text;
}

std::string code(const std::string& text) { return "`" + text + "`"; }

const char* endian_name(Endian e) { return e == Endian::Little ? "little" : "big"; }

/// Byte order only matters for multi-byte elements.
const char* endian_cell(Endian e, std::size_t element_size) {
    return element_size > 1 ? endian_name(e) : "-";
}

std::string to_lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
    return text;
}

/// Anchor of the "Message <id>: <name>" heading.
std::string message_anchor(const Message& m) {
    return "#message-" + std::to_string(m.id) + "-" + to_lower(m.name);
}

/// Anchor of the "Enum <name>" heading. Renderers number repeated anchors, which happens
/// when enum names differ only by case.
std::string enum_anchor(const Schema& s, std::size_t index) {
    const std::string name = to_lower(s.enums.at(index).name);
    std::size_t repeats = 0;
    for (std::size_t i = 0; i < index; ++i) {
        if (to_lower(s.enums[i].name) == name) ++repeats;
    }
    return "#enum-" + name + (repeats == 0 ? "" : "-" + std::to_string(repeats));
}

std::string type_cell(const Schema& s, const Field& f) {
    const std::string suffix = "[" + std::to_string(f.count) + "]";
    if (f.kind == FieldKind::Text) return code("char" + suffix);
    const std::string array = f.is_array ? suffix : "";
    if (f.kind == FieldKind::Prim) return code(prim_schema_name(f.prim) + array);
    return "[" + code(s.enums.at(f.enum_index).name + array) + "](" + enum_anchor(s, f.enum_index) + ")";
}

std::string size_cell(const Field& f, std::size_t element_size) {
    const std::string total = std::to_string(f.wire_size);
    if (!f.is_array || element_size == 1) return total;
    return total + " (" + std::to_string(f.count) + " x " + std::to_string(element_size) + ")";
}

std::size_t frame_size(const Schema& s, const Message& m) {
    return kHeaderSize + m.wire_size + crc_size(s.crc);
}

void emit_overview(std::ostream& o, const Schema& s) {
    std::size_t largest = 0;
    for (const Message& m : s.messages) largest = std::max(largest, frame_size(s, m));
    o << "## Overview\n\n"
      << "| Property | Value |\n|---|---|\n"
      << "| Name | " << code(s.name) << " |\n"
      << "| Protocol version | " << static_cast<unsigned>(s.version) << " |\n"
      << "| Frame endianness | " << endian_name(s.endian) << " |\n"
      << "| Sync byte | " << hex(s.sync, 1) << " |\n"
      << "| Checksum | " << crc_spec(s.crc).name << " |\n"
      << "| UDP port | " << s.udp_port << " |\n"
      << "| Messages | " << s.messages.size() << " |\n"
      << "| Frame overhead | " << kHeaderSize + crc_size(s.crc) << " bytes |\n"
      << "| Largest frame | " << largest << " bytes |\n\n";
}

void emit_frame(std::ostream& o, const Schema& s) {
    const std::string versions =
        s.version == 1 ? "Always 1"
                       : "1 to " + std::to_string(s.version) + ", and not older than the message's \"since\" version";
    const std::string notes[] = {
        "Always " + hex(s.sync, 1),
        versions,
        "See [Messages](#messages)",
        "Must equal the payload size of the message",
    };
    static_assert(sizeof notes / sizeof notes[0] == sizeof kHeaderFields / sizeof kHeaderFields[0],
                  "one note per header field");
    o << "## Frame layout\n\n"
      << "Offsets are in bytes; `n` is the payload length.\n\n"
      << "| Offset | Size | Field | Endianness | Notes |\n|---|---|---|---|---|\n";
    std::size_t offset = 0;
    std::size_t index = 0;
    for (const HeaderField& f : kHeaderFields) {
        o << "| " << offset << " | " << f.size << " | " << f.name << " | " << endian_cell(s.endian, f.size)
          << " | " << notes[index++] << " |\n";
        offset += f.size;
    }
    const std::size_t crc_bytes = crc_size(s.crc);
    o << "| " << offset << " | n | Payload | per message | Fields in declaration order, no padding |\n"
      << "| " << offset << " + n | " << crc_bytes << " | CRC | " << endian_cell(s.endian, crc_bytes)
      << " | See [Checksum](#checksum) |\n\n";
}

void emit_checksum(std::ostream& o, const Schema& s) {
    const CrcSpec& crc = crc_spec(s.crc);
    const std::size_t bytes = crc_size(s.crc);
    const char* const reflected = crc.reflected ? "yes" : "no";
    o << "## Checksum\n\n"
      << "| Parameter | Value |\n|---|---|\n"
      << "| Algorithm | " << crc.name << " |\n"
      << "| Width | " << crc.width << " bits |\n"
      << "| Polynomial | " << hex(crc.poly, bytes) << " |\n"
      << "| Initial value | " << hex(crc.init, bytes) << " |\n"
      << "| Input reflected | " << reflected << " |\n"
      << "| Output reflected | " << reflected << " |\n"
      << "| Final XOR | " << hex(crc.xor_out, bytes) << " |\n"
      << "| Check value for \"123456789\" | " << hex(crc.check, bytes) << " |\n"
      << "| Coverage | Version through end of payload (offsets 1 to " << kHeaderSize - 1
      << " + n); the sync byte is excluded |\n\n";
}

void emit_index(std::ostream& o, const Schema& s) {
    o << "## Messages\n\n"
      << "| ID | Hex | Message | Since version | Payload size | Frame size | Description |\n"
      << "|---|---|---|---|---|---|---|\n";
    for (const Message& m : s.messages) {
        o << "| " << m.id << " | " << hex(m.id, 2) << " | [" << code(m.name) << "](" << message_anchor(m)
          << ") | " << static_cast<unsigned>(m.since) << " | " << m.wire_size << " | " << frame_size(s, m)
          << " | " << escape_markdown(m.doc) << " |\n";
    }
    o << "\nIn the tables below, \"Offset\" counts from the start of the payload and \"Frame offset\" from the "
         "sync byte. Array elements are contiguous and endianness applies to each element.\n\n";
}

void emit_message(std::ostream& o, const Schema& s, const Message& m) {
    o << "### Message " << m.id << ": " << code(m.name) << "\n\n";
    if (!m.doc.empty()) o << escape_markdown(m.doc) << "\n\n";
    if (m.fields.empty()) {
        o << "This message has no payload.\n\n";
        return;
    }
    o << "| Offset | Frame offset | Size | Field | Type | Endianness | Description |\n"
      << "|---|---|---|---|---|---|---|\n";
    for (const Field& f : m.fields) {
        const std::size_t element_size = prim_size(field_prim(s, f));
        o << "| " << f.offset << " | " << kHeaderSize + f.offset << " | " << size_cell(f, element_size) << " | "
          << code(f.name) << " | " << type_cell(s, f) << " | " << endian_cell(m.endian, element_size) << " | "
          << escape_markdown(f.doc) << " |\n";
    }
    o << '\n';
}

void emit_enum(std::ostream& o, const EnumDef& e) {
    o << "### Enum " << code(e.name) << "\n\n"
      << "Encoded as " << code(prim_schema_name(e.underlying)) << "; receivers reject any other value.\n\n"
      << "| Value | Hex | Name |\n|---|---|---|\n";
    for (const EnumValue& v : e.values) {
        o << "| " << v.value << " | " << hex(static_cast<std::uint64_t>(v.value), prim_size(e.underlying))
          << " | " << code(v.name) << " |\n";
    }
    o << '\n';
}

}  // namespace

std::string escape_markdown(std::string_view text) {
    constexpr std::string_view kSpecial = "\\`*_{}[]<>()#|~&$!";
    std::string out;
    out.reserve(text.size());
    bool leading = true;          // only spaces seen so far
    bool leading_digits = false;  // only digits seen so far
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        const unsigned char byte = static_cast<unsigned char>(c);
        if (byte <= 0x20U || byte == 0x7FU) {
            const bool crlf = c == '\r' && i + 1 < text.size() && text[i + 1] == '\n';
            if (!leading && !crlf) out += ' ';  // leading spaces could start a code block
            leading_digits = false;
            continue;
        }
        const bool digit = c >= '0' && c <= '9';
        // "- x", "+ x", "1. x" and "1) x" would start a list, "---" a rule.
        const bool block_marker = (leading && (c == '-' || c == '+')) || (leading_digits && c == '.');
        if (block_marker || kSpecial.find(c) != std::string_view::npos) out += '\\';
        out += c;
        leading_digits = digit && (leading || leading_digits);
        leading = false;
    }
    return out;
}

std::string emit_markdown(const Schema& s, std::string_view source_name) {
    std::ostringstream o;
    o.imbue(std::locale::classic());
    o << "# " << escape_markdown(s.title) << " interface control document\n\n"
      << "Generated by protocol-codegen from " << escape_markdown(source_name) << ". Do not edit.\n\n";
    emit_overview(o, s);
    emit_frame(o, s);
    emit_checksum(o, s);
    emit_index(o, s);
    for (const Message& m : s.messages) emit_message(o, s, m);
    if (!s.enums.empty()) {
        o << "## Enums\n\n";
        for (const EnumDef& e : s.enums) emit_enum(o, e);
    }
    o << "## Encoding rules\n\n"
      << "- Integers are two's complement; floats are IEEE-754.\n"
      << "- `bool` is one byte, 0 or 1; receivers reject any other value.\n"
      << "- `char[N]` is N raw bytes; it is not required to be NUL-terminated.\n";
    return o.str();
}

}  // namespace pcg
