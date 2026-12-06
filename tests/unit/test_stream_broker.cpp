/**
 * @file tests/unit/test_stream_broker.cpp
 * @brief Unit tests for the Windows streaming broker's bounded line protocol.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <array>
#include <string>
#include <string_view>
#include <utility>

// local includes
#include "src/stream_broker.h"

TEST(StreamBrokerTest, ParsesOnlyFixedLocalOperations) {
  using stream_broker::operation;
  using stream_broker::parse_request;
  using namespace std::literals;

  for (const auto &[text, role] : std::array {
         std::pair {"KDS1 STATUS\n"sv, operation::status},
         std::pair {"KDS1 INGEST\n"sv, operation::ingest},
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
