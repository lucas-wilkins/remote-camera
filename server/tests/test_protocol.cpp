//
// protocol.h against the test vectors in protocol.md §9: each struct encodes to exactly those bytes,
// and those bytes decode to the same values.
//

#include <cctype>
#include <cstdint>
#include <string>

#include "check.h"
#include "control_helpers.h"
#include "protocol.h"


using namespace protocol;


namespace
{

constexpr uint64_t CLIENT_ID = 0x0123456789ABCDEF;
constexpr uint64_t IMAGE_ID = 0x1122334455667788;
constexpr uint64_t FRAME_SEQ = 0xA1A2A3A4A5A6A7A8;


// Bytes from a vector as protocol.md writes it: hex pairs, separated by whitespace.
std::string hex(const std::string& text)
{
    std::string bytes;
    std::string pair;

    for (const char c : text)
    {
        if (std::isspace(static_cast<unsigned char>(c)))
            continue;

        pair += c;

        if (pair.size() == 2)
        {
            bytes += static_cast<char>(std::stoi(pair, nullptr, 16));
            pair.clear();
        }
    }

    CHECK(pair.empty());

    return bytes;
}

}


TEST(protocol_struct_sizes)
{
    CHECK_EQ(sizeof(Hello), size_t{15});
    CHECK_EQ(sizeof(ControlHeader), size_t{9});
    CHECK_EQ(sizeof(MessageHeader), size_t{34});
    CHECK_EQ(sizeof(ImageDataHeader), size_t{79});
    CHECK_EQ(sizeof(DataAck), size_t{4});
    CHECK_EQ(sizeof(Goodbye), size_t{13});
    CHECK_EQ(sizeof(PreviewHeader), size_t{48});
}


TEST(protocol_hello_vectors)
{
    const std::string data = hex("52 43 41 4d 01 00 02 ef cd ab 89 67 45 23 01");
    const std::string control = hex("52 43 41 4d 01 00 00 ef cd ab 89 67 45 23 01");

    CHECK(encodeHello(Role::Data, CLIENT_ID) == data);
    CHECK(encodeHello(Role::Control, CLIENT_ID) == control);
    CHECK(encodeHello(Role::Preview, CLIENT_ID) == hex("52 43 41 4d 01 00 03 ef cd ab 89 67 45 23 01"));

    const Hello decoded = readStruct<Hello>(data);

    CHECK_EQ(decoded.magic, HELLO_MAGIC);
    CHECK_EQ(decoded.version, uint16_t{1});
    CHECK_EQ(int{decoded.role}, 2);
    CHECK_EQ(decoded.client_id, CLIENT_ID);
}


TEST(protocol_control_vectors)
{
    const std::string status = hex("00 0a 00 00 00 00 00 00 00");
    const std::string capture = hex("01 07 00 00 00 08 00 00 00 88 77 66 55 44 33 22 11");
    const std::string exposure = hex("02 08 00 00 00 08 00 00 00 10 27 00 00 00 00 00 00");
    const std::string gain = hex("03 09 00 00 00 04 00 00 00 00 00 00 40");

    CHECK(status_command(10) == status);
    CHECK(capture_command(7, IMAGE_ID) == capture);
    CHECK(exposure_command(8, 10000) == exposure);
    CHECK(gain_command(9, 2.0f) == gain);
    CHECK(control_frame(ControlType::PreviewStart, 11) == hex("04 0b 00 00 00 00 00 00 00"));
    CHECK(control_frame(ControlType::PreviewStop, 12) == hex("05 0c 00 00 00 00 00 00 00"));

    const ControlHeader header = readStruct<ControlHeader>(capture);

    CHECK_EQ(int{header.type}, static_cast<int>(ControlType::Capture));
    CHECK_EQ(header.request_id, uint32_t{7});
    CHECK_EQ(header.length, uint32_t{8});
    CHECK_EQ(readStruct<uint64_t>(capture.substr(sizeof(ControlHeader))), IMAGE_ID);
}


TEST(protocol_message_vectors)
{
    const std::string reply = hex(
        "ef cd ab 89 67 45 23 01 07 00 00 00 88 77 66 55"
        "44 33 22 11 a8 a7 a6 a5 a4 a3 a2 a1 00 00 11 00"
        "00 00 43 61 70 74 75 72 65 20 72 65 71 75 65 73"
        "74 65 64");

    const std::string event = hex(
        "00 00 00 00 00 00 00 00 00 00 00 00 88 77 66 55"
        "44 33 22 11 a8 a7 a6 a5 a4 a3 a2 a1 02 02 00 00"
        "00 00");

    CHECK(encodeMessage(Message{CLIENT_ID, 7, IMAGE_ID, FRAME_SEQ, MessageStatus::Ok, MessageEvent::None,
                                "Capture requested"}) == reply);

    CHECK(encodeMessage(Message{0, 0, IMAGE_ID, FRAME_SEQ, MessageStatus::Info, MessageEvent::FrameDelivered,
                                ""}) == event);

    const std::string started = hex(
        "00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00"
        "00 00 00 00 00 00 00 00 00 00 00 00 02 06 0f 00"
        "00 00 50 72 65 76 69 65 77 20 73 74 61 72 74 65"
        "64");

    CHECK(encodeMessage(Message{0, 0, 0, 0, MessageStatus::Info, MessageEvent::PreviewStarted, "Preview started"}) == started);

    const MessageHeader header = readStruct<MessageHeader>(reply);

    CHECK_EQ(header.client_id, CLIENT_ID);
    CHECK_EQ(header.request_id, uint32_t{7});
    CHECK_EQ(header.image_id, IMAGE_ID);
    CHECK_EQ(header.frame_seq, FRAME_SEQ);
    CHECK_EQ(int{header.status}, static_cast<int>(MessageStatus::Ok));
    CHECK_EQ(int{header.event}, static_cast<int>(MessageEvent::None));
    CHECK_EQ(header.length, uint32_t{17});
    CHECK_EQ(reply.substr(sizeof(MessageHeader)), std::string("Capture requested"));
}


TEST(protocol_image_header_vector)
{
    const std::string bytes = hex(
        "52 49 4d 47 88 77 66 55 44 33 22 11 a8 a7 a6 a5"
        "a4 a3 a2 a1 00 01 00 15 8d 3a 93 75 e4 12 18 00"
        "84 1b 01 35 82 00 00 00 00 00 00 10 27 00 00 00"
        "00 00 00 00 00 00 40 d8 0f 00 00 e0 0b 00 00 e0"
        "17 00 00 52 47 31 32 01 00 00 00 00 00 00 0b");

    ImageDataHeader header{};

    header.magic = IMAGE_MAGIC;
    header.image_id = IMAGE_ID;
    header.frame_seq = FRAME_SEQ;
    header.status = static_cast<uint8_t>(FrameStatus::Ok);
    header.attempt = 1;
    header.timestamp = 1734700000123456789;
    header.bytesused = 18580480;
    header.frame_duration = 33333;
    header.exposure = 10000;
    header.analogue_gain = 2.0f;
    header.width = 4056;
    header.height = 3040;
    header.stride = 6112;
    header.pixel_format = 0x32314752;
    header.format_modifier = 0x0B00000000000001;

    CHECK(bytesOf(header) == bytes);

    const ImageDataHeader decoded = readStruct<ImageDataHeader>(bytes);

    CHECK_EQ(decoded.magic, IMAGE_MAGIC);
    CHECK_EQ(decoded.image_id, IMAGE_ID);
    CHECK_EQ(decoded.frame_seq, FRAME_SEQ);
    CHECK_EQ(decoded.attempt, uint16_t{1});
    CHECK_EQ(decoded.timestamp, int64_t{1734700000123456789});
    CHECK_EQ(decoded.bytesused, uint32_t{18580480});
    CHECK_EQ(decoded.analogue_gain, 2.0f);
    CHECK_EQ(decoded.stride, uint32_t{6112});
    CHECK_EQ(decoded.format_modifier, uint64_t{0x0B00000000000001});
}


TEST(protocol_preview_header_vector)
{
    const std::string bytes = hex(
        "52 50 56 57 a8 a7 a6 a5 a4 a3 a2 a1 15 8d 3a 93"
        "75 e4 12 18 a8 61 00 00 00 00 00 00 00 00 00 41"
        "80 02 00 00 e0 01 00 00 4a 50 45 47 00 28 00 00");

    const PreviewHeader header{PREVIEW_MAGIC, FRAME_SEQ, 1734700000123456789, 25000, 8.0f, 640, 480, JPEG_FOURCC, 10240};

    CHECK(bytesOf(header) == bytes);

    const PreviewHeader decoded = readStruct<PreviewHeader>(bytes);

    CHECK_EQ(decoded.magic, PREVIEW_MAGIC);
    CHECK_EQ(decoded.preview_seq, FRAME_SEQ);
    CHECK_EQ(decoded.timestamp, uint64_t{1734700000123456789});
    CHECK_EQ(decoded.exposure, int64_t{25000});
    CHECK(decoded.analogue_gain == 8.0f);
    CHECK_EQ(decoded.width, uint32_t{640});
    CHECK_EQ(decoded.height, uint32_t{480});
    CHECK_EQ(decoded.pixel_format, uint32_t{0x4745504A});
    CHECK_EQ(decoded.length, uint32_t{10240});
}


TEST(protocol_ack_vector)
{
    CHECK(bytesOf(DataAck{ACK_MAGIC}) == hex("52 41 43 4b"));
}


TEST(protocol_goodbye_vector)
{
    CHECK(encodeGoodbye(GoodbyeReason::Replaced, 0x0123456789ABCDEF) == hex("52 42 59 45 01 ef cd ab 89 67 45 23 01"));
}


TEST(protocol_text_is_cut_on_a_utf8_boundary)
{
    // 'é' is two bytes; cutting after its first would leave half a character.
    const std::string text = std::string(MAX_MESSAGE_TEXT - 1, 'a') + "\xC3\xA9";

    CHECK_EQ(std::string(truncateUtf8(text, MAX_MESSAGE_TEXT)), std::string(MAX_MESSAGE_TEXT - 1, 'a'));
}
