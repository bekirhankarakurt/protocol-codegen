#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <sstream>
#include <string>
#include <string_view>

#include "emit.hpp"
#include "json.hpp"

namespace pcg {

namespace {

/// Every hard keyword of Python 3; soft keywords such as "match" are valid names.
constexpr std::initializer_list<std::string_view> kKeywords = {
    "False",  "None",   "True",  "and",    "as",   "assert", "async",  "await",    "break",
    "class",  "continue", "def", "del",    "elif", "else",   "except", "finally",  "for",
    "from",   "global", "if",    "import", "in",   "is",     "lambda", "nonlocal", "not",
    "or",     "pass",   "raise", "return", "try",  "while",  "with",   "yield"};

/// Standard modules the generated file imports; a file of the same name would shadow them.
constexpr std::initializer_list<std::string_view> kImportedModules = {"binascii", "dataclasses",
                                                                      "enum", "struct", "typing"};

/// Module-level names and builtins the generated code relies on.
constexpr std::initializer_list<std::string_view> kModuleNames = {
    "ProtocolError", "encode_frame", "decode_frame", "frame_crc", "kSync",         "kVersion",
    "kHeaderSize",   "kCrcSize",     "OverflowError", "TypeError", "ValueError",   "bytes",
    "getattr",       "isinstance",   "len",           "list",      "memoryview",   "next",
    "iter",          "setattr",      "super",         "tuple",     "type",         "range"};

const char* const kRuntime = R"py(

class Status(_enum.Enum):
    """Why a frame or message was rejected; names match the C++ Status enum."""

    Truncated = 1  # fewer bytes than the frame requires
    BadSync = 2  # first byte is not the sync marker
    BadLength = 3  # payload length does not match the message definition
    BadCrc = 4  # checksum mismatch
    UnknownMessage = 5  # message id not defined by the schema
    UnsupportedVersion = 6  # protocol version not understood or too old for the message
    InvalidValue = 7  # field carries a value outside its domain


class ProtocolError(ValueError):
    """Raised for every malformed frame and unencodable message; see `status`."""

    def __init__(self, status, detail):
        super().__init__(f"{status.name}: {detail}")
        self.status = status


class _Int:
    def __init__(self, low, high):
        self.low = low
        self.high = high

    def to_wire(self, value):
        if not isinstance(value, int) or isinstance(value, bool):
            raise ValueError(f"expected an integer, got {type(value).__name__}")
        if not self.low <= value <= self.high:
            raise ValueError(f"value is outside [{self.low}, {self.high}]")
        return value

    def from_wire(self, raw):
        return raw


class _Float:
    def __init__(self, code):
        self.packer = _struct.Struct("<" + code)

    def to_wire(self, value):
        if not isinstance(value, (int, float)) or isinstance(value, bool):
            raise ValueError(f"expected a number, got {type(value).__name__}")
        try:
            number = float(value)
            self.packer.pack(number)
        except OverflowError:
            raise ValueError("number is too large for the field") from None
        return number

    def from_wire(self, raw):
        return raw


class _Bool:
    def to_wire(self, value):
        if not isinstance(value, bool):
            raise ValueError(f"expected a bool, got {type(value).__name__}")
        return int(value)

    def from_wire(self, raw):
        if raw > 1:
            raise ValueError(f"{raw} is not a bool")
        return raw == 1


class _Enum:
    def __init__(self, enum_type):
        self.enum_type = enum_type

    def to_wire(self, value):
        return int(self.enum_type(value))

    def from_wire(self, raw):
        return self.enum_type(raw)


class _Text:
    def __init__(self, size):
        self.size = size

    def to_wire(self, value):
        if not isinstance(value, bytes):
            raise ValueError(f"expected bytes, got {type(value).__name__}")
        if len(value) != self.size:
            raise ValueError(f"expected exactly {self.size} bytes, got {len(value)}")
        return value

    def from_wire(self, raw):
        return raw


def _default(factory):
    return _dataclasses.field(default_factory=factory)


class _Message:
    """Payload codec shared by all messages, driven by the class's field table."""

    def encode(self) -> bytes:
        """Returns the payload; raises ProtocolError if a field is outside its domain."""
        wire = []
        for name, codec, count in self._fields:
            value = getattr(self, name)
            try:
                if count is None:
                    wire.append(codec.to_wire(value))
                    continue
                if not isinstance(value, (list, tuple)):
                    raise ValueError(f"expected a list, got {type(value).__name__}")
                if len(value) != count:
                    raise ValueError(f"expected exactly {count} elements, got {len(value)}")
                for element in value:
                    wire.append(codec.to_wire(element))
            except ValueError as error:
                raise ProtocolError(Status.InvalidValue, f"{self.kName}.{name}: {error}") from None
        return self._layout.pack(*wire)

    @classmethod
    def decode(cls, payload):
        """Parses exactly one payload; raises ProtocolError if it is malformed."""
        if len(payload) != cls.kWireSize:
            raise ProtocolError(
                Status.BadLength, f"{cls.kName} needs {cls.kWireSize} payload bytes, got {len(payload)}"
            )
        wire = iter(cls._layout.unpack(payload))
        message = cls()
        for name, codec, count in cls._fields:
            try:
                if count is None:
                    value = codec.from_wire(next(wire))
                else:
                    value = [codec.from_wire(next(wire)) for _ in range(count)]
            except ValueError as error:
                raise ProtocolError(Status.InvalidValue, f"{cls.kName}.{name}: {error}") from None
            setattr(message, name, value)
        return message

)py";

const char* const kFraming = R"py(

def encode_frame(message: Message, version: int = kVersion) -> bytes:
    """Returns one complete frame (header, payload, CRC) for `message`.

    `version` selects the protocol version to speak; it must not be older than the
    message's introduction (kSince) nor newer than kVersion.
    """
    if not isinstance(message, _Message):
        raise TypeError(f"expected a message, got {type(message).__name__}")
    if not message.kSince <= version <= kVersion:
        raise ProtocolError(
            Status.UnsupportedVersion, f"{message.kName} cannot be sent as version {version}"
        )
    body = _HEADER.pack(kSync, version, message.kId, message.kWireSize) + message.encode()
    return body + _CRC.pack(frame_crc(memoryview(body)[1:]))


def decode_frame(data) -> _typing.Tuple[Message, int]:
    """Decodes the frame at the start of the bytes-like `data`.

    Returns the message and the frame length. Raises ProtocolError: Truncated means
    more bytes are needed, any other status means the frame is bad.
    """
    view = memoryview(data).cast("B")
    if len(view) > 0 and view[0] != kSync:
        raise ProtocolError(Status.BadSync, f"first byte is 0x{view[0]:02X}")
    if len(view) < kHeaderSize:
        raise ProtocolError(Status.Truncated, "incomplete header")
    _, version, message_id, length = _HEADER.unpack_from(view)
    if not 1 <= version <= kVersion:
        raise ProtocolError(Status.UnsupportedVersion, f"version {version}")
    crc_offset = kHeaderSize + length
    total = crc_offset + kCrcSize
    if len(view) < total:
        raise ProtocolError(Status.Truncated, f"frame needs {total} bytes, got {len(view)}")
    if frame_crc(view[1:crc_offset]) != _CRC.unpack_from(view, crc_offset)[0]:
        raise ProtocolError(Status.BadCrc, "checksum mismatch")
    message_type = _MESSAGES.get(message_id)
    if message_type is None:
        raise ProtocolError(Status.UnknownMessage, f"id {message_id}")
    if version < message_type.kSince:
        raise ProtocolError(
            Status.UnsupportedVersion, f"{message_type.kName} does not exist in version {version}"
        )
    return message_type.decode(view[kHeaderSize:crc_offset]), total
)py";

bool contains(std::initializer_list<std::string_view> names, std::string_view name) {
    return std::find(names.begin(), names.end(), name) != names.end();
}

[[noreturn]] void reject(const std::string& what, const std::string& name, const char* why) {
    throw Error("python: " + what + " '" + name + "' " + why);
}

void require_not_keyword(const std::string& what, const std::string& name) {
    if (contains(kKeywords, name)) reject(what, name, "is a Python keyword");
}

void require_type_name(const std::string& what, const std::string& name) {
    require_not_keyword(what, name);
    if (contains(kModuleNames, name)) reject(what, name, "is used by the generated module");
}

/// Rejects names that are valid in C++ but would break the generated module.
void check_names(const Schema& s) {
    require_not_keyword("schema name", s.name);
    if (contains(kImportedModules, s.name)) reject("schema name", s.name, "shadows a standard module");
    for (const EnumDef& e : s.enums) {
        require_type_name("enum", e.name);
        for (const EnumValue& v : e.values) {
            require_not_keyword("value of " + e.name, v.name);
            if (v.name == "mro") reject("value of " + e.name, v.name, "is not allowed in a Python enum");
        }
    }
    for (const Message& m : s.messages) {
        require_type_name("message", m.name);
        for (const Field& f : m.fields) require_not_keyword("field of " + m.name, f.name);
    }
}

/// Length of the well-formed UTF-8 sequence at the start of `text`, 0 if there is none.
std::size_t utf8_length(std::string_view text) {
    const auto byte = [&](std::size_t i) { return static_cast<unsigned>(static_cast<unsigned char>(text[i])); };
    const unsigned lead = byte(0);
    if (lead < 0x80U) return 1;
    const std::size_t length = lead >= 0xF0U ? 4 : lead >= 0xE0U ? 3 : 2;
    if (lead < 0xC2U || lead > 0xF4U || text.size() < length) return 0;
    for (std::size_t i = 1; i < length; ++i) {
        if ((byte(i) & 0xC0U) != 0x80U) return 0;
    }
    const unsigned second = byte(1);
    const bool overlong = (lead == 0xE0U && second < 0xA0U) || (lead == 0xF0U && second < 0x90U);
    const bool out_of_range = (lead == 0xEDU && second > 0x9FU) || (lead == 0xF4U && second > 0x8FU);
    return overlong || out_of_range ? 0 : length;
}

/// Python refuses source files that are not valid UTF-8, even inside comments.
std::string comment_text(std::string_view text) {
    std::string out;
    while (!text.empty()) {
        const std::size_t length = utf8_length(text);
        const bool printable = length > 0 && static_cast<unsigned char>(text[0]) >= 0x20U;
        if (printable) {
            out += text.substr(0, length);
        } else {
            out += '?';
        }
        text.remove_prefix(std::max<std::size_t>(length, 1));
    }
    return out;
}

/// Format character of the struct module. Bool uses "B" because "?" accepts any byte.
char struct_code(Prim prim) {
    switch (prim) {
        case Prim::U8: return 'B';
        case Prim::I8: return 'b';
        case Prim::U16: return 'H';
        case Prim::I16: return 'h';
        case Prim::U32: return 'I';
        case Prim::I32: return 'i';
        case Prim::U64: return 'Q';
        case Prim::I64: return 'q';
        case Prim::F32: return 'f';
        case Prim::F64: return 'd';
        case Prim::Bool: return 'B';
    }
    return 'B';
}

const char* prim_codec(Prim prim) {
    switch (prim) {
        case Prim::U8: return "_Int(0, 0xFF)";
        case Prim::I8: return "_Int(-0x80, 0x7F)";
        case Prim::U16: return "_Int(0, 0xFFFF)";
        case Prim::I16: return "_Int(-0x8000, 0x7FFF)";
        case Prim::U32: return "_Int(0, 0xFFFFFFFF)";
        case Prim::I32: return "_Int(-0x80000000, 0x7FFFFFFF)";
        case Prim::U64: return "_Int(0, 0xFFFFFFFFFFFFFFFF)";
        case Prim::I64: return "_Int(-0x8000000000000000, 0x7FFFFFFFFFFFFFFF)";
        case Prim::F32: return "_Float(\"f\")";
        case Prim::F64: return "_Float(\"d\")";
        case Prim::Bool: return "_Bool()";
    }
    return "";
}

std::string field_codec(const Schema& s, const Field& f) {
    switch (f.kind) {
        case FieldKind::Prim: return prim_codec(f.prim);
        case FieldKind::Enum: return "_Enum(" + s.enums[f.enum_index].name + ")";
        case FieldKind::Text: return "_Text(" + std::to_string(f.count) + ")";
    }
    return "";
}

std::string field_format(const Schema& s, const Field& f) {
    if (f.kind == FieldKind::Text) return std::to_string(f.count) + "s";
    return (f.is_array ? std::to_string(f.count) : "") + struct_code(field_prim(s, f));
}

/// Zero when the enum defines it, like a value-initialized C++ member; otherwise the first value.
std::string enum_default(const EnumDef& e) {
    const auto zero = std::find_if(e.values.begin(), e.values.end(),
                                   [](const EnumValue& v) { return v.value == 0; });
    return e.name + "." + (zero != e.values.end() ? *zero : e.values.front()).name;
}

/// Annotation and default value of a field, e.g. ": int = 0". Defaults that mention
/// other names are deferred, because a field may shadow those names in the class body.
std::string field_declaration(const Schema& s, const Field& f) {
    if (f.kind == FieldKind::Text) return ": bytes = _default(lambda: bytes(" + std::to_string(f.count) + "))";
    std::string type = "int";
    std::string value = "0";
    if (f.kind == FieldKind::Enum) {
        type = s.enums[f.enum_index].name;
        value = enum_default(s.enums[f.enum_index]);
    } else if (f.prim == Prim::Bool) {
        type = "bool";
        value = "False";
    } else if (f.prim == Prim::F32 || f.prim == Prim::F64) {
        type = "float";
        value = "0.0";
    }
    if (f.is_array) {
        return ": _typing.List[" + type + "] = _default(lambda: [" + value + "] * " + std::to_string(f.count) + ")";
    }
    return ": " + type + " = " + (f.kind == FieldKind::Enum ? "_default(lambda: " + value + ")" : value);
}

void emit_enum(std::ostream& o, const EnumDef& e) {
    o << "\n\nclass " << e.name << "(_enum.IntEnum):\n";
    for (const EnumValue& v : e.values) o << "    " << v.name << " = " << v.value << '\n';
}

void emit_message(std::ostream& o, const Schema& s, const Message& m) {
    o << "\n\n@_dataclasses.dataclass\nclass " << m.name << "(_Message):\n";
    if (!m.doc.empty()) o << "    # " << comment_text(m.doc) << '\n';
    o << "    kId = " << m.id << '\n'
      << "    kSince = " << static_cast<unsigned>(m.since) << '\n'
      << "    kWireSize = " << m.wire_size << '\n'
      << "    kName = \"" << m.name << "\"\n"
      << "    _layout = _struct.Struct(\"" << (m.endian == Endian::Little ? '<' : '>');
    for (const Field& f : m.fields) o << field_format(s, f);
    o << "\")\n    _fields = (\n";
    for (const Field& f : m.fields) {
        const bool repeated = f.is_array && f.kind != FieldKind::Text;
        o << "        (\"" << f.name << "\", " << field_codec(s, f) << ", "
          << (repeated ? std::to_string(f.count) : "None") << "),\n";
    }
    o << "    )\n\n";
    for (const Field& f : m.fields) {
        o << "    " << f.name << field_declaration(s, f);
        if (!f.doc.empty()) o << "  # " << comment_text(f.doc);
        o << '\n';
    }
}

}  // namespace

std::string emit_python(const Schema& s, std::string_view source_name) {
    check_names(s);
    const char order = s.endian == Endian::Little ? '<' : '>';
    const bool crc16 = s.crc == CrcKind::Crc16;
    std::ostringstream o;
    o << "# Generated by protocol-codegen from " << comment_text(source_name) << ". Do not edit.\n"
      << "from __future__ import annotations\n\n"
      << "import binascii as _binascii\n"
      << "import dataclasses as _dataclasses\n"
      << "import enum as _enum\n"
      << "import struct as _struct\n"
      << "import typing as _typing\n\n"
      << "kSync = " << static_cast<unsigned>(s.sync) << '\n'
      << "kVersion = " << static_cast<unsigned>(s.version) << '\n'
      << "kHeaderSize = " << kHeaderSize << "  # sync, version, message id, payload length\n"
      << "kCrcSize = " << crc_size(s.crc) << '\n'
      << "_HEADER = _struct.Struct(\"" << order << "BBHH\")\n"
      << "_CRC = _struct.Struct(\"" << order << (crc16 ? 'H' : 'I') << "\")\n"
      << kRuntime
      << "\ndef frame_crc(data) -> int:\n"
      << "    \"\"\"" << crc_spec(s.crc).name << " of the bytes-like `data`.\"\"\"\n"
      << "    return " << (crc16 ? "_binascii.crc_hqx(data, 0xFFFF)" : "_binascii.crc32(data)") << '\n';
    for (const EnumDef& e : s.enums) emit_enum(o, e);
    for (const Message& m : s.messages) emit_message(o, s, m);

    o << "\n\nMessage = _typing.Union[\n";
    for (const Message& m : s.messages) o << "    " << m.name << ",\n";
    o << "]\n\n_MESSAGES = {\n";
    for (const Message& m : s.messages) o << "    " << m.name << ".kId: " << m.name << ",\n";
    o << "}\n" << kFraming;
    return o.str();
}

}  // namespace pcg
