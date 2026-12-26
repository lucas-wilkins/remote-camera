//
// Wire protocol version 1 (docs/protocol.md): constants, enums, the packed structs, and encoding
// helpers. Everything on the wire is little-endian, which is the Raspberry Pi's (and the PC's) own
// byte order, so the structs are written as they are.
//

#ifndef SERVER_PROTOCOL_H
#define SERVER_PROTOCOL_H

#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

static_assert(std::endian::native == std::endian::little, "the wire structs are written in native byte order");


namespace protocol
{

// Magic numbers and version (§2)
constexpr uint32_t HELLO_MAGIC = 0x4D414352;   // "RCAM"
constexpr uint32_t IMAGE_MAGIC = 0x474D4952;   // "RIMG"
constexpr uint32_t ACK_MAGIC = 0x4B434152;     // "RACK"
constexpr uint32_t GOODBYE_MAGIC = 0x45594252; // "RBYE"
constexpr uint32_t PREVIEW_MAGIC = 0x57565052; // "RPVW"

// The fourcc of a preview frame's body (§7.4).
constexpr uint32_t JPEG_FOURCC = 0x4745504A;   // "JPEG"

constexpr uint16_t VERSION = 1;


// Limits (§2)
constexpr uint32_t MAX_CONTROL_PAYLOAD = 4096;
constexpr uint32_t MAX_MESSAGE_TEXT = 4096;
constexpr size_t MAX_MESSAGE_CLIENTS = 8;
constexpr size_t MAX_QUEUED_MESSAGES = 1000;
constexpr std::chrono::seconds HANDSHAKE_TIMEOUT{5};
constexpr size_t MAX_PREVIEW_CLIENTS = 4;
constexpr uint32_t MAX_PREVIEW_BYTES = 4 * 1024 * 1024;

constexpr int64_t MAX_EXPOSURE_US = 2147483647;


enum class Role : uint8_t
{
    Control = 0,
    Message = 1,
    Data = 2,
    Preview = 3,
};


enum class ControlType : uint8_t
{
    Status = 0,
    Capture = 1,
    SetExposure = 2,
    SetGain = 3,
    PreviewStart = 4,
    PreviewStop = 5,
};


enum class MessageStatus : uint8_t
{
    Ok = 0,
    Error = 1,
    Info = 2,
};


enum class MessageEvent : uint8_t
{
    None = 0,
    FrameCaptured = 1,
    FrameDelivered = 2,
    FrameFailed = 3,
    CameraAvailable = 4,
    CameraUnavailable = 5,
    PreviewStarted = 6,
    PreviewStopped = 7,
};


enum class FrameStatus : uint8_t
{
    Ok = 0,
    Cancelled = 1,
    CameraError = 2,
};


#pragma pack(push, 1)

struct Hello
{
    uint32_t magic;
    uint16_t version;
    uint8_t role;
    uint64_t client_id;
};


struct ControlHeader
{
    uint8_t type;
    uint32_t request_id;
    uint32_t length;
};


struct MessageHeader
{
    uint64_t client_id;
    uint32_t request_id;
    uint64_t image_id;
    uint64_t frame_seq;
    uint8_t status;
    uint8_t event;
    uint32_t length;
};


struct ImageDataHeader
{
    uint32_t magic;
    uint64_t image_id;
    uint64_t frame_seq;
    uint8_t status;
    uint16_t attempt;
    uint64_t timestamp;
    uint32_t bytesused;
    int64_t frame_duration;
    int64_t exposure;
    float analogue_gain;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t pixel_format;
    uint64_t format_modifier;
};


struct DataAck
{
    uint32_t magic;
};

// Sent on the control or data port to a client that is being replaced, just before its connection is closed (§3.5).
struct Goodbye
{
    uint32_t magic;
    uint8_t reason;
    uint64_t by_client_id;
};

// One preview frame (§7.4), followed by `length` bytes of JPEG.
struct PreviewHeader
{
    uint32_t magic;
    uint64_t preview_seq;
    uint64_t timestamp;
    int64_t exposure;
    float analogue_gain;
    uint32_t width;
    uint32_t height;
    uint32_t pixel_format;
    uint32_t length;
};

#pragma pack(pop)


enum class GoodbyeReason : uint8_t
{
    Replaced = 1,   // a newer client, with a different client_id, completed its handshake
};


static_assert(sizeof(Hello) == 15);
static_assert(sizeof(ControlHeader) == 9);
static_assert(sizeof(MessageHeader) == 34);
static_assert(sizeof(ImageDataHeader) == 79);
static_assert(sizeof(DataAck) == 4);
static_assert(sizeof(Goodbye) == 13);
static_assert(sizeof(PreviewHeader) == 48);


// A struct's bytes, as sent.
template <class T>
std::string bytesOf(const T& value)
{
    return std::string(reinterpret_cast<const char*>(&value), sizeof(T));
}


// A struct read from the start of bytes, which must hold at least sizeof(T).
template <class T>
T readStruct(std::string_view bytes)
{
    T value;
    std::memcpy(&value, bytes.data(), sizeof(T));

    return value;
}


inline std::string encodeHello(Role role, uint64_t client_id)
{
    return bytesOf(Hello{HELLO_MAGIC, VERSION, static_cast<uint8_t>(role), client_id});
}


inline std::string encodeGoodbye(GoodbyeReason reason, uint64_t by_client_id)
{
    return bytesOf(Goodbye{GOODBYE_MAGIC, static_cast<uint8_t>(reason), by_client_id});
}


/*
 * A message as sent on the message port (§5): its header fields, and its text.
 */
struct Message
{
    uint64_t client_id = 0;
    uint32_t request_id = 0;
    uint64_t image_id = 0;
    uint64_t frame_seq = 0;
    MessageStatus status = MessageStatus::Info;
    MessageEvent event = MessageEvent::None;
    std::string text;
};


// text cut to at most limit bytes, without splitting a UTF-8 character.
inline std::string_view truncateUtf8(std::string_view text, size_t limit = MAX_MESSAGE_TEXT)
{
    if (text.size() <= limit)
        return text;

    // Step back over continuation bytes (10xxxxxx) so the cut lands on the start of a character.
    size_t end = limit;

    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80)
        end--;

    return text.substr(0, end);
}


// The header and text, ready to write. Text over MAX_MESSAGE_TEXT bytes is truncated.
inline std::string encodeMessage(const Message& message)
{
    const std::string_view text = truncateUtf8(message.text);

    const MessageHeader header{
        message.client_id,
        message.request_id,
        message.image_id,
        message.frame_seq,
        static_cast<uint8_t>(message.status),
        static_cast<uint8_t>(message.event),
        static_cast<uint32_t>(text.size()),
    };

    return bytesOf(header) + std::string(text);
}


inline const char* statusName(MessageStatus status)
{
    switch (status)
    {
    case MessageStatus::Ok:    return "OK";
    case MessageStatus::Error: return "ERROR";
    case MessageStatus::Info:  return "INFO";
    }

    return "?";
}


inline const char* roleName(Role role)
{
    switch (role)
    {
    case Role::Control: return "control";
    case Role::Message: return "message";
    case Role::Data:    return "data";
    case Role::Preview: return "preview";
    }

    return "?";
}

}


#endif //SERVER_PROTOCOL_H
