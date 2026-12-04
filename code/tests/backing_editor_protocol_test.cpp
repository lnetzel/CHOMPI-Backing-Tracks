#include "BackingEditorProtocol.h"
#include "hid/midi_parser.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

using namespace chompi;
using namespace daisy;

static void TestFrameRoundTrip()
{
    const uint8_t payload[] = {0, 1, 0x7f, 64};
    uint8_t bytes[kBackingEditorMaxFrameBytes] = {};
    size_t length = 0;
    assert(EncodeBackingEditorFrame(
                                    static_cast<uint8_t>(
                                        BackingEditorCommand::WriteSet),
                                    17, payload, sizeof(payload), bytes,
                                    sizeof(bytes), length));
    BackingEditorFrame frame = {};
    assert(DecodeBackingEditorFrame(bytes, length, frame));
    assert(frame.command == static_cast<uint8_t>(BackingEditorCommand::WriteSet));
    assert(frame.sequence == 17);
    assert(frame.payload_length == sizeof(payload));
    assert(memcmp(frame.payload, payload, sizeof(payload)) == 0);

    bytes[length - 1] ^= 1;
    assert(!DecodeBackingEditorFrame(bytes, length, frame));
}

static void TestFrameBounds()
{
    uint8_t payload[kBackingEditorMaxPayload] = {};
    uint8_t bytes[kBackingEditorMaxFrameBytes] = {};
    size_t length = 0;
    assert(EncodeBackingEditorFrame(1, 0, payload, sizeof(payload), bytes,
                                    sizeof(bytes), length));
    assert(length == kBackingEditorMaxFrameBytes);
    assert(!EncodeBackingEditorFrame(1, 0, payload,
                                     sizeof(payload) + 1, bytes,
                                     sizeof(bytes), length));
    payload[3] = 0x80;
    assert(!EncodeBackingEditorFrame(1, 0, payload, sizeof(payload), bytes,
                                     sizeof(bytes), length));
}

static void TestSevenBitNumbers()
{
    uint8_t bytes[5] = {};
    size_t offset = 0;
    const uint32_t expected = 0x1ffffu;
    assert(BackingEditorWrite7(expected, bytes, sizeof(bytes), offset, 3));
    assert(offset == 3);
    offset = 0;
    uint32_t actual = 0;
    assert(BackingEditorRead7(bytes, 3, offset, actual, 3));
    assert(actual == expected && offset == 3);
    assert(!BackingEditorWrite7(0x200000u, bytes, sizeof(bytes), offset, 3));

    offset = 0;
    assert(BackingEditorWrite7(UINT32_MAX, bytes, sizeof(bytes), offset, 5));
    offset = 0;
    assert(BackingEditorRead7(bytes, 5, offset, actual, 5));
    assert(actual == UINT32_MAX);
    bytes[4] = 0x10;
    offset = 0;
    assert(!BackingEditorRead7(bytes, 5, offset, actual, 5));
}

static void TestCrc32()
{
    const uint8_t bytes[] = "123456789";
    assert(BackingEditorCrc32(bytes, sizeof(bytes) - 1) == 0xcbf43926u);
}

static void TestUploadBytePacking()
{
    const uint8_t packed[] = {0x55, 0x01, 0x7f, 0x02, 0x7e, 0x03, 0x7d, 0x04};
    uint8_t bytes[7] = {};
    assert(BackingEditorUnpackBytes(packed, sizeof(packed), bytes,
                                    sizeof(bytes), 7));
    const uint8_t expected[] = {0x81, 0x7f, 0x82, 0x7e, 0x83, 0x7d, 0x84};
    assert(memcmp(bytes, expected, sizeof(expected)) == 0);
    assert(!BackingEditorUnpackBytes(packed, sizeof(packed) - 1, bytes,
                                     sizeof(bytes), 7));
}

static void TestRealtimeInsideSysEx()
{
    MidiParser parser;
    parser.Init();
    MidiEvent event = {};
    assert(!parser.Parse(0xf0, &event));
    assert(!parser.Parse(0x7d, &event));
    assert(parser.Parse(0xf8, &event));
    assert(event.type == SystemRealTime && event.srt_type == TimingClock);
    assert(!parser.Parse(0x43, &event));
    assert(parser.Parse(0xf7, &event));
    assert(event.type == SystemCommon && event.sc_type == SystemExclusive);
    assert(event.sysex_message_len == 2);
    assert(event.sysex_data[0] == 0x7d && event.sysex_data[1] == 0x43);
}

static void TestMalformedSysExResynchronizes()
{
    MidiParser parser;
    parser.Init();
    MidiEvent event = {};
    assert(!parser.Parse(0xf0, &event));
    assert(!parser.Parse(0x7d, &event));
    assert(!parser.Parse(0x90, &event));
    assert(!parser.Parse(60, &event));
    assert(parser.Parse(100, &event));
    assert(event.type == NoteOn && event.data[0] == 60 && event.data[1] == 100);
}

int main()
{
    TestFrameRoundTrip();
    TestFrameBounds();
    TestSevenBitNumbers();
    TestCrc32();
    TestUploadBytePacking();
    TestRealtimeInsideSysEx();
    TestMalformedSysExResynchronizes();
    puts("backing_editor_protocol_test: OK");
    return 0;
}
