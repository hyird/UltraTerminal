#include <iostream>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>

#include "ultraterimal/protocol/stream.protocol.h"

namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
} // namespace
int main() {
    using namespace ultraterimal::protocol;
    try {
        for (const std::size_t size : {std::size_t{1}, std::size_t{255}, std::size_t{256}, kMaximumControlBytes, kMaximumMessageBytes}) {
            const auto header = encodeStreamHeader(size);
            require(header.has_value(), "Valid size rejected");
            const auto decoded = decodeStreamHeader(*header);
            require(decoded && !decoded->keepalive && !decoded->padded && decoded->bodyBytes == size, "Stream size round trip failed");
        }
        const StreamHeader networkOrder{std::byte{0}, std::byte{1}, std::byte{2}, std::byte{3}};
        const auto netDecoded = decodeStreamHeader(networkOrder);
        require(netDecoded && !netDecoded->keepalive && !netDecoded->padded && netDecoded->bodyBytes == 0x010203, "Not network byte order");
        require(encodeStreamHeader(0x010203) == networkOrder, "Wrong header bytes");
        require(!encodeStreamHeader(0), "Empty record accepted");
        require(!encodeStreamHeader(std::numeric_limits<std::size_t>::max()), "Truncated oversized length");
        const auto keepalive = decodeStreamHeader(kKeepaliveStreamHeader);
        require(keepalive && keepalive->keepalive && !keepalive->padded && keepalive->bodyBytes == 0, "Keepalive decode failed");
        require(!decodeStreamHeader(StreamHeader{std::byte{255}, std::byte{255}, std::byte{255}, std::byte{255}}), "Hostile length accepted");
        require(!decodeStreamHeader(*encodeStreamHeader(kMaximumControlBytes + 1), kMaximumControlBytes), "Control quota bypassed");
        require(!encodeStreamHeader(1, 0), "Invalid zero quota accepted");
        require(!decodeStreamHeader(networkOrder, kMaximumMessageBytes + 1), "Invalid oversized quota accepted");

        require(quicDropWindowPadBytes(259) == 0, "Below drop window unexpectedly padded");
        require(quicDropWindowPadBytes(557) == 0, "Above drop window unexpectedly padded");
        for (const std::size_t size : {std::size_t{260}, std::size_t{380}, std::size_t{556}}) {
            const std::size_t pad = quicDropWindowPadBytes(size);
            require(pad > 0 && pad <= kMaximumStreamPadBytes, "Drop window pad bytes out of range");
            require(kStreamHeaderBytes + kStreamPadLengthBytes + size + pad >= kQuicDropWindowTargetRecordBytes, "Padded record still inside drop window");
            const std::string payload(size, 'x');
            const auto record = encodePaddedStreamRecord(payload, pad, kMaximumControlBytes);
            require(record.has_value(), "Valid padded record rejected");
            require(record->size() == kStreamHeaderBytes + kStreamPadLengthBytes + size + pad, "Padded record length mismatch");
            const auto headerSpan = std::as_bytes(std::span(record->data(), kStreamHeaderBytes));
            const std::span<const std::byte, kStreamHeaderBytes> fixedHeader(headerSpan.data(), kStreamHeaderBytes);
            const auto decoded = decodeStreamHeader(fixedHeader, kMaximumControlBytes);
            require(decoded && !decoded->keepalive && decoded->padded && decoded->bodyBytes == record->size() - kStreamHeaderBytes, "Padded header decode failed");
            const auto bodySpan = std::as_bytes(std::span(record->data() + kStreamHeaderBytes, decoded->bodyBytes));
            const auto payloadBytes = validatePaddedStreamPayloadSize(bodySpan, kMaximumControlBytes);
            require(payloadBytes && *payloadBytes == size, "Padded payload size validation failed");
            require(std::string_view(record->data() + kStreamHeaderBytes + kStreamPadLengthBytes, *payloadBytes) == payload, "Padded payload content mismatch");
            for (std::size_t i = kStreamHeaderBytes + kStreamPadLengthBytes + size; i < record->size(); ++i) {
                require((*record)[i] == '\0', "Padding bytes were not zero-filled");
            }
        }

        require(!encodePaddedStreamRecord("", 8), "Empty padded payload accepted");
        require(!encodePaddedStreamRecord("abc", kMaximumStreamPadBytes + 1), "Oversized pad length accepted");
        require(!encodePaddedStreamRecord(std::string(kMaximumControlBytes + 1, 'a'), 0, kMaximumControlBytes), "Oversized padded payload accepted");
        const StreamHeader shortPadded{std::byte{0x80}, std::byte{0}, std::byte{0}, std::byte{2}};
        require(!decodeStreamHeader(shortPadded, kMaximumMessageBytes), "Truncated padded body accepted");
        const StreamHeader oversizedPadded{std::byte{0x80}, std::byte{0x01}, std::byte{0x10}, std::byte{0}};
        require(!decodeStreamHeader(oversizedPadded, kMaximumControlBytes), "Padded body exceeding quota accepted");
        const std::byte invalidPadLen[] = {std::byte{0x02}, std::byte{0x01}, std::byte{0x41}};
        require(!validatePaddedStreamPayloadSize(invalidPadLen, kMaximumMessageBytes), "Invalid pad length accepted");
        const std::byte emptyPayloadAfterPad[] = {std::byte{0x00}, std::byte{0x01}, std::byte{0x00}};
        require(!validatePaddedStreamPayloadSize(emptyPayloadAfterPad, kMaximumMessageBytes), "Zero payload after pad accepted");
        const std::byte tooSmallWire[] = {std::byte{0x00}, std::byte{0x00}};
        require(!validatePaddedStreamPayloadSize(tooSmallWire, kMaximumMessageBytes), "Header-only padded body accepted");
        const std::byte exactOversizedPayload[] = {std::byte{0x00}, std::byte{0x00}, std::byte{0x41}, std::byte{0x42}};
        require(!validatePaddedStreamPayloadSize(exactOversizedPayload, 1), "Payload exceeding maximum accepted");

        std::cout << "PASS: unified native stream framing, keepalive, drop-window padding and bounds\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
