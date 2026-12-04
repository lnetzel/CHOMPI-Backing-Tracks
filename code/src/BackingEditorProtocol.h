#pragma once

#include <stddef.h>
#include <stdint.h>

namespace chompi
{

constexpr size_t kBackingEditorMaxFrameBytes = 128;
constexpr size_t kBackingEditorHeaderBytes = 8;
constexpr size_t kBackingEditorMaxPayload
    = kBackingEditorMaxFrameBytes - kBackingEditorHeaderBytes - 1;
constexpr uint8_t kBackingEditorResponseBit = 0x40;

enum class BackingEditorCommand : uint8_t
{
    Hello = 1,
    Status = 2,
    ReadSet = 3,
    ListTracks = 4,
    BeginSet = 5,
    WriteSet = 6,
    ValidateSet = 7,
    CommitSet = 8,
    Cancel = 9,
    UploadBegin = 10,
    UploadData = 11,
    UploadCommit = 12,
    UploadCancel = 13
};

enum class BackingEditorResult : uint8_t
{
    Ok,
    Error,
    Busy,
    Stale,
    Invalid,
    NotFound,
    Unsupported,
    SessionExpired,
    FileExists,
    UploadError
};

struct BackingEditorFrame
{
    uint8_t command;
    uint8_t sequence;
    uint8_t payload[kBackingEditorMaxPayload];
    size_t payload_length;
};

inline uint8_t BackingEditorCrc7(const uint8_t *bytes, size_t length)
{
    uint8_t crc = 0;
    for(size_t i = 0; i < length; ++i)
    {
        crc ^= bytes[i] & 0x7fu;
        for(uint8_t bit = 0; bit < 7; ++bit)
            crc = (crc & 0x40u) != 0
                      ? static_cast<uint8_t>(((crc << 1u) ^ 0x09u) & 0x7fu)
                      : static_cast<uint8_t>((crc << 1u) & 0x7fu);
    }
    return crc;
}

inline uint32_t BackingEditorCrc32(const uint8_t *bytes, size_t length)
{
    uint32_t crc = 0xffffffffu;
    for(size_t i = 0; i < length; ++i)
    {
        crc ^= bytes[i];
        for(uint8_t bit = 0; bit < 8; ++bit)
            crc = (crc & 1u) != 0 ? (crc >> 1u) ^ 0xedb88320u : crc >> 1u;
    }
    return ~crc;
}

inline bool DecodeBackingEditorFrame(const uint8_t *bytes,
                                     size_t length,
                                     BackingEditorFrame &frame)
{
    static const uint8_t kPrefix[] = {0x7d, 'C', 'H', 'M', 'P', 1};
    if(bytes == NULL || length < kBackingEditorHeaderBytes + 1
       || length > kBackingEditorMaxFrameBytes)
        return false;
    for(size_t i = 0; i < sizeof(kPrefix); ++i)
        if(bytes[i] != kPrefix[i])
            return false;
    for(size_t i = 0; i < length; ++i)
        if(bytes[i] > 0x7fu)
            return false;
    if(bytes[7] > 0x7fu
       || BackingEditorCrc7(bytes, length - 1) != bytes[length - 1])
        return false;

    frame.command = bytes[6];
    frame.sequence = bytes[7];
    frame.payload_length = length - kBackingEditorHeaderBytes - 1;
    for(size_t i = 0; i < frame.payload_length; ++i)
        frame.payload[i] = bytes[kBackingEditorHeaderBytes + i];
    return true;
}

inline bool EncodeBackingEditorFrame(uint8_t command,
                                     uint8_t sequence,
                                     const uint8_t *payload,
                                     size_t payload_length,
                                     uint8_t *destination,
                                     size_t destination_capacity,
                                     size_t &written)
{
    const size_t frame_length
        = kBackingEditorHeaderBytes + payload_length + 1;
    if(destination == NULL || payload_length > kBackingEditorMaxPayload
       || frame_length > kBackingEditorMaxFrameBytes
       || destination_capacity < frame_length || command > 0x7fu
       || sequence > 0x7fu || (payload_length != 0 && payload == NULL))
        return false;
    for(size_t i = 0; i < payload_length; ++i)
        if(payload[i] > 0x7fu)
            return false;

    destination[0] = 0x7d;
    destination[1] = 'C';
    destination[2] = 'H';
    destination[3] = 'M';
    destination[4] = 'P';
    destination[5] = 1;
    destination[6] = command;
    destination[7] = sequence;
    for(size_t i = 0; i < payload_length; ++i)
        destination[kBackingEditorHeaderBytes + i] = payload[i];
    destination[frame_length - 1]
        = BackingEditorCrc7(destination, frame_length - 1);
    written = frame_length;
    return true;
}

inline bool BackingEditorRead7(const uint8_t *bytes,
                               size_t length,
                               size_t &offset,
                               uint32_t &value,
                               size_t digits)
{
    if(bytes == NULL || digits == 0 || digits > 5
       || offset > length || digits > length - offset)
        return false;
    if(digits == 5 && bytes[offset + 4] > 0x0fu)
        return false;
    value = 0;
    for(size_t i = 0; i < digits; ++i)
    {
        if(bytes[offset] > 0x7fu)
            return false;
        value |= static_cast<uint32_t>(bytes[offset++]) << (7u * i);
    }
    return true;
}

inline bool BackingEditorWrite7(uint32_t value,
                                uint8_t *bytes,
                                size_t capacity,
                                size_t &offset,
                                size_t digits)
{
    if(bytes == NULL || digits == 0 || digits > 5 || offset > capacity
       || digits > capacity - offset
       || (digits < 5 && value >= (1u << (7u * digits))))
        return false;
    for(size_t i = 0; i < digits; ++i)
    {
        bytes[offset++] = static_cast<uint8_t>(value & 0x7fu);
        value >>= 7u;
    }
    return value == 0;
}

inline bool BackingEditorUnpackBytes(const uint8_t *packed,
                                     size_t packed_length,
                                     uint8_t *destination,
                                     size_t destination_capacity,
                                     size_t byte_length)
{
    const size_t expected_length = byte_length + (byte_length + 6u) / 7u;
    if(packed == NULL || destination == NULL || byte_length == 0
       || byte_length > destination_capacity || packed_length != expected_length)
        return false;
    size_t input = 0;
    size_t output = 0;
    while(output < byte_length)
    {
        const uint8_t high_bits = packed[input++];
        if(high_bits > 0x7fu)
            return false;
        const size_t group
            = byte_length - output < 7 ? byte_length - output : 7;
        for(size_t bit = 0; bit < group; ++bit)
        {
            const uint8_t low = packed[input++];
            if(low > 0x7fu)
                return false;
            destination[output++]
                = static_cast<uint8_t>(low | (((high_bits >> bit) & 1u) << 7u));
        }
    }
    return input == packed_length;
}

} // namespace chompi
