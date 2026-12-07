/**
 * @file tests/unit/test_stream_broker.cpp
 * @brief Unit tests for the local streaming broker command and input records.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

// lib includes
extern "C" {
#include <moonlight-common-c/src/Input.h>
}

// local includes
#include "src/stream_broker.h"
#include "src/utility.h"

namespace {
  /** @brief Build one typed Moonlight packet with canonical framing before translation. */
  template<class Packet>
  std::optional<stream_broker::input_record_t> translate(Packet packet, std::uint32_t magic) {
    packet.header.size = util::endian::big(static_cast<std::uint32_t>(sizeof(Packet) - sizeof(packet.header.size)));
    packet.header.magic = util::endian::little(magic);
    return stream_broker::translate_input({reinterpret_cast<const std::uint8_t *>(&packet), sizeof(Packet)});
  }
}  // namespace

TEST(StreamBrokerTest, ParsesOnlyFixedLocalOperations) {
  using stream_broker::operation;
  using stream_broker::parse_request;
  using namespace std::literals;

  for (const auto &[text, role] : std::array {
         std::pair {"KDS1 STATUS\n"sv, operation::status},
         std::pair {"KDS1 INGEST\n"sv, operation::ingest},
         std::pair {"KDS1 INGEST_INPUT\n"sv, operation::ingest_input},
         std::pair {"KDS1 PAIR\n"sv, operation::pair},
       }) {
    const auto request = parse_request(text);
    ASSERT_TRUE(request);
    EXPECT_EQ(request->role, role);
  }

  const auto capture = parse_request("KDS1 CAPTURE 99\n");
  ASSERT_TRUE(capture);
  EXPECT_EQ(capture->role, operation::capture);
  EXPECT_EQ(capture->display, 99U);
  const auto pin = parse_request("KDS1 PIN 0012\n");
  ASSERT_TRUE(pin);
  EXPECT_EQ(pin->role, operation::pin);
  EXPECT_EQ(pin->pin, (std::array {'0', '0', '1', '2'}));
}

TEST(StreamBrokerTest, RejectsNoncanonicalRequestsAndUnboundedOrMixedLines) {
  using namespace std::literals;
  for (const auto text : {
         "KDS2 STATUS\n"sv,
         "kds1 STATUS\n"sv,
         "KDS1 STATUS"sv,
         "KDS1 STATUS\r\n"sv,
         "KDS1 STATUS\nKDS1 PAIR\n"sv,
         "KDS1 INGEST arbitrary-state\n"sv,
         "KDS1 INGEST_INPUT 49000\n"sv,
         "KDS1 PAIR 47989\n"sv,
         "KDS1 CAPTURE \\Device\\Display1\n"sv,
         "KDS1 CAPTURE \n"sv,
         "KDS1 CAPTURE 01\n"sv,
         "KDS1 CAPTURE +1\n"sv,
         "KDS1 CAPTURE 100\n"sv,
         "KDS1 PIN 12x4\n"sv,
         "KDS1 PIN 12345\n"sv,
         "KDS1 PIN 123\0\n"sv,
       }) {
    EXPECT_FALSE(stream_broker::parse_request(text));
  }
  EXPECT_FALSE(stream_broker::parse_request("KDS1 CAPTURE " + std::string(stream_broker::request_limit, '1') + '\n'));
}

TEST(StreamBrokerTest, SerializesKeyboardButtonsAndResetWithOnlyAllowedFields) {
  using stream_broker::input_record_t;
  NV_KEYBOARD_PACKET key {};
  key.keyCode = util::endian::little(static_cast<short>(0x8047));  // Normalized VK_G.
  const input_record_t down {'R', 'D', 'I', '1', 1, 1, 0x47};
  const input_record_t up {'R', 'D', 'I', '1', 1, 0, 0x47};
  EXPECT_EQ(translate(key, KEY_DOWN_EVENT_MAGIC), down);
  EXPECT_EQ(translate(key, KEY_UP_EVENT_MAGIC), up);
  key.keyCode = util::endian::little(static_cast<short>(255));
  EXPECT_FALSE(translate(key, KEY_DOWN_EVENT_MAGIC));

  NV_MOUSE_BUTTON_PACKET button {};
  button.button = 5;
  const input_record_t x2 {'R', 'D', 'I', '1', 4, 1, 5};
  EXPECT_EQ(translate(button, MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5), x2);
  button.button = 6;
  EXPECT_FALSE(translate(button, MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5));
  const input_record_t reset {'R', 'D', 'I', '1', 7};
  EXPECT_EQ(stream_broker::encode_input(stream_broker::input_kind::reset), reset);
}

TEST(StreamBrokerTest, SerializesSignedMotionAndScrollAndClampsAbsoluteToPrimarySurface) {
  using stream_broker::input_record_t;
  NV_REL_MOUSE_MOVE_PACKET motion {};
  motion.deltaX = util::endian::big(static_cast<short>(-120));
  motion.deltaY = util::endian::big(static_cast<short>(258));
  const input_record_t relative {'R', 'D', 'I', '1', 2, 0, 0, 0, 0x88, 0xff, 0xff, 0xff, 0x02, 0x01};
  EXPECT_EQ(translate(motion, MOUSE_MOVE_REL_MAGIC_GEN5), relative);

  NV_ABS_MOUSE_MOVE_PACKET absolute {};
  absolute.width = util::endian::big(static_cast<short>(1279));
  absolute.height = util::endian::big(static_cast<short>(719));
  absolute.x = util::endian::big(static_cast<short>(1280));
  absolute.y = util::endian::big(static_cast<short>(-1));
  const input_record_t position {'R', 'D', 'I', '1', 3, 0, 0, 0, 0xff, 0xff};
  EXPECT_EQ(translate(absolute, MOUSE_MOVE_ABS_MAGIC), position);
  absolute.width = 0;
  EXPECT_FALSE(translate(absolute, MOUSE_MOVE_ABS_MAGIC));

  NV_SCROLL_PACKET vertical {};
  vertical.scrollAmt1 = util::endian::big(static_cast<short>(-30));
  const input_record_t vscroll {'R', 'D', 'I', '1', 5, 0, 0, 0, 0xe2, 0xff, 0xff, 0xff};
  EXPECT_EQ(translate(vertical, SCROLL_MAGIC_GEN5), vscroll);
  SS_HSCROLL_PACKET horizontal {};
  horizontal.scrollAmount = util::endian::big(static_cast<short>(120));
  const input_record_t hscroll {'R', 'D', 'I', '1', 6, 0, 0, 0, 120};
  EXPECT_EQ(translate(horizontal, SS_HSCROLL_MAGIC), hscroll);
}

TEST(StreamBrokerTest, RejectsUnrecognizedAndInexactMoonlightInput) {
  EXPECT_FALSE(translate(NV_MULTI_CONTROLLER_PACKET {}, MULTI_CONTROLLER_MAGIC_GEN5));
  const std::array<std::uint8_t, 13> relative_with_trailing {0, 0, 0, 8, MOUSE_MOVE_REL_MAGIC_GEN5};
  EXPECT_FALSE(stream_broker::translate_input(relative_with_trailing));
  EXPECT_FALSE(stream_broker::translate_input(std::span {relative_with_trailing}.first(11)));
}
