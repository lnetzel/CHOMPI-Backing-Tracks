#include "hardware.h"
#include "temp_led_stuff.h"
#include "BackingMixer.h"
#include "BackingFeedback.h"
#include "BackingMidi.h"
#include "BackingSet.h"
#include "BackingTiming.h"
#include "BackingTransport.h"
#include "BackingBpmEditor.h"
#include "BackingSettings.h"
#include "BackingWav.h"
#include "BackingEditorProtocol.h"
#include "diskio.h"
#include "fatfs.h"
#include "util/sd_diskio.h"
#include "hid/midi.h"

#include <atomic>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

using namespace daisy;
using namespace chompi;

static Hardware hardware;
static MidiUartHandler midi_uart;
static MidiUsbHandler usb_midi;
static SdmmcHandler sdmmc;
static FatFSInterface fatfs;
static BackingSet backing_set;
static BackingRing playback_ring;
static BackingTransport transport;
static BackingTiming timing;
static BackingBpmEditor bpm_editor;
static BackingMidi midi_output;
static BackingClick metronome_click;
static FIL set_file;
static FIL wave_file;
static FIL settings_file;
static FIL editor_upload_file;
static BackingSet editor_candidate_set;
static char set_json[kBackingMaxSetBytes + 1];
static char editor_candidate_json[kBackingMaxSetBytes + 1];
static char settings_bytes[kBackingSettingsMaxBytes + 1];
static char settings_verify_bytes[kBackingSettingsMaxBytes + 1];
static const char kBackingDirectory[] = "BACKING-TRACKS/";
static char wave_path[kBackingMaxPath + sizeof(kBackingDirectory)];
static int16_t DSY_SDRAM_BSS playback_samples[2 * 262144];
static int16_t read_buffer[8192];

static constexpr uint32_t kPlaybackRingFrames = 262144;
static constexpr uint32_t kReadChunkFrames = 4096;
static constexpr uint32_t kPrebufferFrames = 48000;
static constexpr int kKeyCount = 15;
static constexpr int kMidiClockToggleKey
    = static_cast<int>(Hardware::SwId::KEY_16);
static constexpr int kMidiClockModifierKey
    = static_cast<int>(Hardware::SwId::KEY_26);
static constexpr uint8_t kMidiClockLed = 0;
static constexpr int kAdvanceToggleKey
    = static_cast<int>(Hardware::SwId::KEY_17);
static constexpr uint8_t kAdvanceModeLed = 1;
static const int kBpmSelectorKeys[5] = {
    static_cast<int>(Hardware::SwId::KEY_18),
    static_cast<int>(Hardware::SwId::KEY_19),
    static_cast<int>(Hardware::SwId::KEY_20),
    static_cast<int>(Hardware::SwId::KEY_21),
    static_cast<int>(Hardware::SwId::KEY_22)};
static const uint8_t kBpmSelectorLeds[5] = {2, 3, 4, 5, 6};
static constexpr uint8_t kEncoder1Led = 1;
static constexpr uint8_t kEncoder2Led = 2;
static constexpr uint8_t kEncoder3Led = 3;
static constexpr uint8_t kEncoder4Led = 4;
static constexpr uint8_t kLoopLed = 8;
static const int kWhiteKeys[kKeyCount] = {
    static_cast<int>(Hardware::SwId::KEY_1),
    static_cast<int>(Hardware::SwId::KEY_2),
    static_cast<int>(Hardware::SwId::KEY_3),
    static_cast<int>(Hardware::SwId::KEY_4),
    static_cast<int>(Hardware::SwId::KEY_5),
    static_cast<int>(Hardware::SwId::KEY_6),
    static_cast<int>(Hardware::SwId::KEY_7),
    static_cast<int>(Hardware::SwId::KEY_8),
    static_cast<int>(Hardware::SwId::KEY_9),
    static_cast<int>(Hardware::SwId::KEY_10),
    static_cast<int>(Hardware::SwId::KEY_11),
    static_cast<int>(Hardware::SwId::KEY_12),
    static_cast<int>(Hardware::SwId::KEY_13),
    static_cast<int>(Hardware::SwId::KEY_14),
    static_cast<int>(Hardware::SwId::KEY_15)};
static const uint8_t kWhiteKeyLeds[kKeyCount] = {
    24, 23, 22, 21, 20, 19, 18, 17, 16, 15, 14, 13, 12, 11, 10};
static std::atomic<uint32_t> midi_entry_publication{1};
static std::atomic<bool> midi_clock_enabled_snapshot{true};
static std::atomic<uint8_t> advance_mode_snapshot{
    static_cast<uint8_t>(BackingAdvance::Wait)};
static std::atomic<uint32_t> advance_edit_request{0};
static std::atomic<uint32_t> handled_advance_edit_request{0};
static std::atomic<uint32_t> bpm_request_revision{0};
static std::atomic<uint32_t> bpm_ack_revision{0};
static std::atomic<uint32_t> bpm_request_generation{0};
static std::atomic<uint32_t> bpm_request_song{0};
static std::atomic<uint32_t> bpm_request_value{0};
static std::atomic<uint32_t> bpm_request_deadline{0};
static std::atomic<bool> bpm_ack_success{false};
static std::atomic<bool> bpm_ack_uncertain{false};
static std::atomic<uint32_t> bpm_set_generation{0};
static std::atomic<uint32_t> bpm_feedback{0};
static std::atomic<uint32_t> bpm_feedback_until{0};
static std::atomic<bool> bpm_editor_invalid_flash{false};
static std::atomic<bool> close_file_request{false};
static std::atomic<bool> finish_request{false};
static std::atomic<bool> reload_set_request{false};
static std::atomic<bool> clipping{false};
static std::atomic<bool> storage_error{false};
static std::atomic<bool> midi_error{false};
static std::atomic<bool> set_valid{false};
static std::atomic<int> failed_song{-1};
static std::atomic<bool> card_present{false};
static std::atomic<bool> settings_dirty{false};
static std::atomic<bool> settings_missing{true};
static std::atomic<bool> settings_error{false};
static std::atomic<bool> settings_saving{false};
static std::atomic<bool> editor_transaction_active{false};
static std::atomic<bool> editor_upload_active{false};
static std::atomic<bool> editor_committing{false};
static std::atomic<uint32_t> audio_set_readers{0};
static std::atomic<uint32_t> settings_revision{0};
static std::atomic<uint32_t> settings_changed_at{0};
static uint8_t level_steps[5] = {16, 16, 0, 16, 16};
static std::atomic<uint32_t> displayed_levels{0};
static std::atomic<int> displayed_control{-1};
static std::atomic<uint32_t> level_changed_at{0};
static std::atomic<uint32_t> beat_at{0};
static std::atomic<bool> beat_downbeat{false};
static std::atomic<bool> beat_seen{false};
static uint32_t settings_generation = 0;
static uint32_t active_set_revision = 0;
static int active_settings_slot = -1;
static std::atomic<uint8_t> active_page{0};
static bool previous_play = false;
static bool previous_stop = false;
static bool previous_midi_toggle_key = false;
static bool previous_advance_toggle_key = false;
static size_t set_json_length = 0;
static bool previous_keys[kKeyCount] = {};
static bool timing_started = false;
static uint32_t applied_midi_entry_publication = UINT32_MAX;
static bool resume_phase_valid = false;
static uint64_t resume_phase = 0;
static uint32_t handled_bpm_ack_revision = 0;
static volatile uint32_t audio_ticks = 0;
static bool wave_open = false;
static bool editor_session_active = false;
static bool editor_candidate_valid = false;
static uint16_t editor_session_id = 0;
static uint32_t editor_last_activity = 0;
static uint32_t editor_base_revision = 0;
static size_t editor_expected_length = 0;
static size_t editor_received_length = 0;
static uint8_t editor_tx_buffer[kBackingEditorMaxFrameBytes + 2];
static size_t editor_tx_length = 0;
static bool editor_tx_pending = false;
static std::atomic_flag usb_midi_tx_lock = ATOMIC_FLAG_INIT;
static constexpr size_t kEditorTrackListLimit = 512;
static constexpr size_t kEditorDirectoryEntryLimit = 4096;
static constexpr size_t kEditorUploadNameMax = 100;
static constexpr size_t kEditorUploadChunkBytes = 96;
static constexpr uint32_t kEditorMaxUploadBytes = 64u * 1024u * 1024u;
static const char kEditorUploadTemporary[]
    = "BACKING-TRACKS/TRACKS/CHOMPI-UPLOAD.TMP";
static char DSY_SDRAM_BSS
    editor_track_paths[kEditorTrackListLimit][kBackingMaxPath + 1];
static size_t editor_track_count = 0;
static bool editor_track_cache_valid = false;
static bool editor_track_cache_overflow = false;
static bool editor_upload_file_open = false;
static uint32_t editor_upload_expected_size = 0;
static uint32_t editor_upload_expected_crc = 0;
static uint32_t editor_upload_received = 0;
static char editor_upload_path[kBackingMaxPath + sizeof(kBackingDirectory)];
static uint8_t editor_upload_bytes[kEditorUploadChunkBytes];

static bool EditorCancelUpload(bool remove_temporary);
static bool wave_eof = false;
static uint32_t wave_frames_read = 0;
static uint32_t wave_file_bytes = 0;
static BackingWavInfo wave_info = {};

class GainSmoother
{
  public:
    void SetStep(uint8_t step) { target_ = static_cast<float>(step) / 32.f; }
    float Next()
    {
        current_ += (target_ - current_) * .002f;
        return current_;
    }
    void Init(uint8_t step)
    {
        current_ = target_ = static_cast<float>(step) / 32.f;
    }

  private:
    float current_ = 0.f;
    float target_ = 0.f;
};

static GainSmoother gains[5];

static int SelectedSongIndex()
{
    const uint32_t encoded_song
        = midi_entry_publication.load(std::memory_order_acquire) & 0x1fu;
    return encoded_song == 0 ? -1 : static_cast<int>(encoded_song - 1u);
}

static bool SendUsbMidiByte(uint8_t byte)
{
    if(usb_midi_tx_lock.test_and_set(std::memory_order_acquire))
    {
        midi_error.store(true, std::memory_order_release);
        return true;
    }
    usb_midi.SendMessage(&byte, 1);
    usb_midi_tx_lock.clear(std::memory_order_release);
    return true;
}

static bool SendMidiByte(uint8_t byte)
{
    const auto uart_send = [&](uint8_t data) {
        if((USART1->ISR & USART_ISR_TXE_TXFNF) == 0)
        {
            midi_error.store(true, std::memory_order_release);
            return false;
        }
        USART1->TDR = data;
        return true;
    };
    return SendMidiBytePair(byte, uart_send, SendUsbMidiByte);
}

static void PublishSelectedSong(int song, bool reset_override = false)
{
    uint32_t published = midi_entry_publication.load(std::memory_order_acquire);
    for(;;)
    {
        const uint32_t encoded_song = published & 0x1fu;
        const int current_song
            = encoded_song == 0 ? -1 : static_cast<int>(encoded_song - 1u);
        if(!reset_override && current_song == song)
            return;
        const uint32_t next_revision = (published & ~0x1fu) + 0x20u;
        const uint32_t next_song
            = song >= 0 ? static_cast<uint32_t>(song + 1) : 0u;
        const uint32_t next = next_revision | next_song;
        if(midi_entry_publication.compare_exchange_weak(
               published, next, std::memory_order_release,
               std::memory_order_acquire))
            return;
    }
}

static void PublishAdvanceEdit(int song, BackingAdvance advance)
{
    uint32_t published = advance_edit_request.load(std::memory_order_acquire);
    for(;;)
    {
        const uint32_t revision = (published & ~0x7fu) + 0x80u;
        const uint32_t next = revision
                              | (static_cast<uint32_t>(song + 1) << 2u)
                              | static_cast<uint32_t>(advance);
        if(advance_edit_request.compare_exchange_weak(
               published, next, std::memory_order_release,
               std::memory_order_acquire))
            return;
    }
}

static bool AdvanceEditPending()
{
    return advance_edit_request.load(std::memory_order_acquire)
           != handled_advance_edit_request.load(std::memory_order_acquire);
}

static void SyncMidiEntry()
{
    if(editor_committing.load(std::memory_order_acquire))
        return;
    const uint32_t publication
        = midi_entry_publication.load(std::memory_order_acquire);
    if(publication == applied_midi_entry_publication)
        return;
    const uint32_t encoded_song = publication & 0x1fu;
    const int song
        = encoded_song == 0 ? -1 : static_cast<int>(encoded_song - 1u);
    const bool valid = set_valid.load(std::memory_order_acquire) && song >= 0
                       && static_cast<size_t>(song) < backing_set.count;
    const bool enabled = valid && backing_set.songs[song].midi_clock;
    const BackingAdvance advance
        = valid ? backing_set.songs[song].advance : BackingAdvance::Wait;
    if(!midi_output.ApplyEntry(enabled, SendMidiByte))
        midi_error.store(true, std::memory_order_release);
    midi_clock_enabled_snapshot.store(enabled, std::memory_order_release);
    advance_mode_snapshot.store(static_cast<uint8_t>(advance),
                                std::memory_order_release);
    applied_midi_entry_publication = publication;
}

static bool ResolveWavePath(const char *relative_path)
{
    const size_t prefix_length = sizeof(kBackingDirectory) - 1;
    const size_t relative_length = strlen(relative_path);
    if(relative_length == 0 || relative_length > kBackingMaxPath
       || prefix_length + relative_length + 1 > sizeof(wave_path))
        return false;
    memcpy(wave_path, kBackingDirectory, prefix_length);
    memcpy(wave_path + prefix_length, relative_path, relative_length);
    wave_path[prefix_length + relative_length] = '\0';
    return true;
}

static bool ReadWaveAt(void *context,
                       uint32_t offset,
                       uint8_t *destination,
                       size_t length)
{
    FIL *file = static_cast<FIL *>(context);
    UINT read = 0;
    return f_lseek(file, offset) == FR_OK
           && f_read(file, destination, static_cast<UINT>(length), &read)
                  == FR_OK
           && read == length;
}

static bool LoadSetFromCard()
{
    failed_song.store(-1, std::memory_order_release);
    if(disk_status(0) != RES_OK)
        return false;
    bool recovered_backup = false;
    if(f_open(&set_file, "BACKING-TRACKS/set.json", FA_READ) != FR_OK)
    {
        if(f_open(&set_file, "BACKING-TRACKS/set.json.BAK", FA_READ) != FR_OK)
            return false;
        recovered_backup = true;
    }
    const FSIZE_t file_size = f_size(&set_file);
    if(file_size == 0 || file_size > kBackingMaxSetBytes)
    {
        f_close(&set_file);
        return false;
    }
    UINT bytes_read = 0;
    const FRESULT result
        = f_read(&set_file, set_json, static_cast<UINT>(file_size), &bytes_read);
    f_close(&set_file);
    if(result != FR_OK || bytes_read != file_size)
        return false;
    set_json[bytes_read] = '\0';
    set_json_length = bytes_read;
    if(!ParseBackingSet(set_json, bytes_read, backing_set))
        return false;
    if(recovered_backup
       && f_rename("BACKING-TRACKS/set.json.BAK",
                   "BACKING-TRACKS/set.json") != FR_OK)
        return false;
    active_set_revision = BackingEditorCrc32(
        reinterpret_cast<const uint8_t *>(set_json), bytes_read);
    return true;
}

enum class SetSaveResult : uint8_t
{
    Success,
    FailedUnchanged,
    CommitUncertain
};

static SetSaveResult SaveSetJson(const char *data, size_t data_length)
{
    static const char temporary[] = "BACKING-TRACKS/set.json.TMP";
    static const char destination[] = "BACKING-TRACKS/set.json";
    static const char backup[] = "BACKING-TRACKS/set.json.BAK";
    if(data == NULL || data_length == 0 || data_length > kBackingMaxSetBytes)
        return SetSaveResult::FailedUnchanged;

    const FRESULT backup_open = f_open(&set_file, backup, FA_READ);
    if(backup_open == FR_OK)
    {
        f_close(&set_file);
        return SetSaveResult::FailedUnchanged;
    }
    if(backup_open != FR_NO_FILE)
        return SetSaveResult::FailedUnchanged;

    UINT bytes_written = 0;
    if(f_open(&set_file, temporary, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK)
        return SetSaveResult::FailedUnchanged;
    bool success = f_write(&set_file, data,
                           static_cast<UINT>(data_length), &bytes_written)
                       == FR_OK
                   && bytes_written == data_length
                   && f_sync(&set_file) == FR_OK;
    if(f_close(&set_file) != FR_OK)
        success = false;
    if(!success || f_open(&set_file, temporary, FA_READ) != FR_OK)
        return SetSaveResult::FailedUnchanged;

    const FSIZE_t verify_size = f_size(&set_file);
    success = verify_size == data_length;
    size_t verified_bytes = 0;
    while(success && verified_bytes < data_length)
    {
        const size_t remaining = data_length - verified_bytes;
        const UINT chunk = static_cast<UINT>(
            remaining < sizeof(read_buffer) ? remaining : sizeof(read_buffer));
        UINT bytes_read = 0;
        success = f_read(&set_file, read_buffer, chunk, &bytes_read) == FR_OK
                  && bytes_read == chunk
                  && memcmp(read_buffer, data + verified_bytes, chunk) == 0;
        verified_bytes += success ? bytes_read : 0;
    }
    if(f_close(&set_file) != FR_OK)
        success = false;
    if(!success)
        return SetSaveResult::FailedUnchanged;

    const FRESULT destination_open = f_open(&set_file, destination, FA_READ);
    if(destination_open == FR_NO_FILE)
        return f_rename(temporary, destination) == FR_OK
                   ? SetSaveResult::Success
                   : SetSaveResult::FailedUnchanged;
    if(destination_open != FR_OK)
        return SetSaveResult::FailedUnchanged;
    if(f_close(&set_file) != FR_OK)
        return SetSaveResult::FailedUnchanged;
    if(f_rename(destination, backup) != FR_OK)
        return SetSaveResult::CommitUncertain;
    if(f_rename(temporary, destination) != FR_OK)
    {
        return f_rename(backup, destination) == FR_OK
                   ? SetSaveResult::FailedUnchanged
                   : SetSaveResult::CommitUncertain;
    }
    f_unlink(backup);
    return SetSaveResult::Success;
}

static bool ReadSettingsSlot(int slot, BackingSettings &settings)
{
    const char *path = slot == 0 ? "BACKING-TRACKS/LEVEL0.json"
                                 : "BACKING-TRACKS/LEVEL1.json";
    UINT bytes_read = 0;
    if(f_open(&settings_file, path, FA_READ) != FR_OK)
        return false;
    const FSIZE_t file_size = f_size(&settings_file);
    const bool valid = file_size > 0
                       && file_size <= kBackingSettingsMaxBytes
                       && f_read(&settings_file, settings_verify_bytes,
                                 static_cast<UINT>(file_size), &bytes_read)
                              == FR_OK
                       && bytes_read == file_size
                       && DecodeBackingSettings(settings_verify_bytes,
                                                bytes_read, settings);
    f_close(&settings_file);
    return valid;
}

static void LoadSettings()
{
    BackingSettings first = {};
    BackingSettings second = {};
    const bool first_valid = ReadSettingsSlot(0, first);
    const bool second_valid = ReadSettingsSlot(1, second);
    if(!first_valid && !second_valid)
    {
        level_steps[0] = 16;
        level_steps[1] = 16;
        level_steps[2] = 0;
        level_steps[3] = 16;
        level_steps[4] = 16;
        settings_missing.store(true, std::memory_order_release);
        settings_error.store(false, std::memory_order_release);
        settings_generation = 0;
        active_settings_slot = -1;
        return;
    }
    const bool choose_second
        = second_valid
          && (!first_valid
              || BackingGenerationNewer(second.generation, first.generation));
    const BackingSettings &selected = choose_second ? second : first;
    for(size_t i = 0; i < kBackingLevelCount; ++i)
        level_steps[i] = selected.levels[i];
    settings_generation = selected.generation;
    active_settings_slot = choose_second ? 1 : 0;
    settings_missing.store(false, std::memory_order_release);
    settings_error.store(false, std::memory_order_release);
}

static void ServiceCardPresence()
{
    static uint32_t last_check = 0;
    const uint32_t now = System::GetNow();
    if(now - last_check < 1000)
        return;
    last_check = now;
    const bool present = disk_status(0) == RES_OK;
    const bool was_present = card_present.exchange(present,
                                                    std::memory_order_acq_rel);
    if(was_present && !present)
    {
        editor_track_cache_valid = false;
        if(!EditorCancelUpload(false))
            storage_error.store(true, std::memory_order_release);
        set_valid.store(false, std::memory_order_release);
        bpm_set_generation.fetch_add(1, std::memory_order_acq_rel);
        storage_error.store(true, std::memory_order_release);
        if(transport.GetState() != BackingTransport::State::Stopped)
            transport.Fail();
    }
    else if(!was_present && present)
    {
        editor_track_cache_valid = false;
        set_valid.store(false, std::memory_order_release);
        bpm_set_generation.fetch_add(1, std::memory_order_acq_rel);
        storage_error.store(true, std::memory_order_release);
    }
}

static bool PreflightSet();
static bool PreflightSet(const BackingSet &candidate);

static void ServiceSetReload()
{
    if(!reload_set_request.load(std::memory_order_acquire)
       || transport.GetState() != BackingTransport::State::Stopped)
        return;
    reload_set_request.store(false, std::memory_order_release);
    bpm_set_generation.fetch_add(1, std::memory_order_acq_rel);
    advance_edit_request.store(0, std::memory_order_release);
    handled_advance_edit_request.store(0, std::memory_order_release);
    set_valid.store(false, std::memory_order_release);
    PublishSelectedSong(-1, true);
    if(disk_status(0) != RES_OK)
        disk_initialize(0);
    if(disk_status(0) != RES_OK)
    {
        storage_error.store(true, std::memory_order_release);
        return;
    }
    f_mount(&fatfs.GetSDFileSystem(), fatfs.GetSDPath(), 1);
    const bool valid = LoadSetFromCard() && PreflightSet();
    set_valid.store(valid, std::memory_order_release);
    storage_error.store(!valid, std::memory_order_release);
    if(valid)
    {
        PublishSelectedSong(0, true);
        LoadSettings();
        for(size_t i = 0; i < kBackingLevelCount; ++i)
            gains[i].Init(level_steps[i]);
    }
}

static void ServiceAdvanceEdit()
{
    const uint32_t request
        = advance_edit_request.load(std::memory_order_acquire);
    if(request == 0
       || request == handled_advance_edit_request.load(std::memory_order_acquire))
        return;

    const int song = static_cast<int>((request >> 2u) & 0x1fu) - 1;
    const BackingAdvance advance
        = static_cast<BackingAdvance>(request & 0x3u);
    const bool valid = transport.GetState() == BackingTransport::State::Stopped
                       && set_valid.load(std::memory_order_acquire)
                       && song >= 0
                       && static_cast<size_t>(song) < backing_set.count
                       && BackingAdvanceName(advance) != NULL;
    if(valid && backing_set.songs[song].advance != advance)
    {
        const BackingAdvance previous = backing_set.songs[song].advance;
        const bool rewritten = RewriteBackingAdvance(
            set_json, set_json_length, static_cast<size_t>(song), advance);
        const SetSaveResult save_result
            = rewritten ? SaveSetJson(set_json, set_json_length)
                        : SetSaveResult::FailedUnchanged;
        if(save_result == SetSaveResult::Success)
        {
            __disable_irq();
            backing_set.songs[song].advance = advance;
            __enable_irq();
            active_set_revision = BackingEditorCrc32(
                reinterpret_cast<const uint8_t *>(set_json), set_json_length);
        }
        else
        {
            if(rewritten)
                RewriteBackingAdvance(set_json, set_json_length,
                                      static_cast<size_t>(song), previous);
            storage_error.store(true, std::memory_order_release);
            if(save_result == SetSaveResult::CommitUncertain)
            {
                set_valid.store(false, std::memory_order_release);
                bpm_set_generation.fetch_add(1, std::memory_order_acq_rel);
                PublishSelectedSong(-1, true);
            }
            const uint32_t latest
                = advance_edit_request.load(std::memory_order_acquire);
            if(latest == request && SelectedSongIndex() == song)
                advance_mode_snapshot.store(static_cast<uint8_t>(previous),
                                            std::memory_order_release);
        }
    }
    else if(!valid)
    {
        const uint32_t latest
            = advance_edit_request.load(std::memory_order_acquire);
        const int selected = SelectedSongIndex();
        if(latest == request && selected >= 0
           && static_cast<size_t>(selected) < backing_set.count)
            advance_mode_snapshot.store(
                static_cast<uint8_t>(backing_set.songs[selected].advance),
                std::memory_order_release);
    }
    handled_advance_edit_request.store(request, std::memory_order_release);
}

static bool BpmDeadlineExpired(uint32_t deadline)
{
    return static_cast<int32_t>(deadline - System::GetNow()) <= 0;
}

static void AcknowledgeBpmSave(uint32_t revision,
                               bool success,
                               bool uncertain)
{
    SD_ClearOperationDeadline();
    bpm_ack_success.store(success, std::memory_order_relaxed);
    bpm_ack_uncertain.store(uncertain, std::memory_order_relaxed);
    bpm_ack_revision.store(revision, std::memory_order_release);
}

static void ServiceBpmEdit()
{
    const uint32_t revision
        = bpm_request_revision.load(std::memory_order_acquire);
    if(revision == 0
       || revision == bpm_ack_revision.load(std::memory_order_acquire))
        return;

    const uint32_t deadline
        = bpm_request_deadline.load(std::memory_order_acquire);
    const uint32_t generation
        = bpm_request_generation.load(std::memory_order_relaxed);
    const uint32_t song
        = bpm_request_song.load(std::memory_order_relaxed);
    const uint16_t requested = static_cast<uint16_t>(
        bpm_request_value.load(std::memory_order_relaxed));

    const bool request_valid
        = set_valid.load(std::memory_order_acquire)
          && generation == bpm_set_generation.load(std::memory_order_acquire)
          && song < backing_set.count
          && SelectedSongIndex() == static_cast<int>(song)
          && transport.GetState() == BackingTransport::State::Stopped;
    if(!request_valid)
    {
        const bool uncertain = !set_valid.load(std::memory_order_acquire)
                               || SD_IsQuarantined();
        if(uncertain)
        {
            set_valid.store(false, std::memory_order_release);
            storage_error.store(true, std::memory_order_release);
        }
        AcknowledgeBpmSave(revision, false, uncertain);
        return;
    }

    if(SD_IsQuarantined())
    {
        set_valid.store(false, std::memory_order_release);
        storage_error.store(true, std::memory_order_release);
        AcknowledgeBpmSave(revision, false, true);
        return;
    }

    if(AdvanceEditPending()
       || settings_dirty.load(std::memory_order_acquire)
       || settings_saving.load(std::memory_order_acquire))
    {
        if(SD_IsQuarantined())
        {
            set_valid.store(false, std::memory_order_release);
            bpm_set_generation.fetch_add(1, std::memory_order_acq_rel);
            storage_error.store(true, std::memory_order_release);
            PublishSelectedSong(-1, true);
            AcknowledgeBpmSave(revision, false, true);
            return;
        }
        if(!BpmDeadlineExpired(deadline))
            return;
        storage_error.store(true, std::memory_order_release);
        AcknowledgeBpmSave(revision, false, false);
        return;
    }

    if(BpmDeadlineExpired(deadline))
    {
        storage_error.store(true, std::memory_order_release);
        AcknowledgeBpmSave(revision, false, false);
        return;
    }

    BackingBpmTokenBackup backup = {};
    const bool rewritten = RewriteBackingBpm(
        set_json, sizeof(set_json), set_json_length, song, requested, &backup);
    const SetSaveResult save_result
        = rewritten ? SaveSetJson(set_json, set_json_length)
                    : SetSaveResult::FailedUnchanged;
    const bool success = save_result == SetSaveResult::Success
                         && !SD_IsQuarantined();
    bool uncertain = save_result == SetSaveResult::CommitUncertain
                     || SD_IsQuarantined();
    if(success)
    {
        __disable_irq();
        backing_set.songs[song].bpm_hundredths = requested;
        __enable_irq();
        active_set_revision = BackingEditorCrc32(
            reinterpret_cast<const uint8_t *>(set_json), set_json_length);
    }
    else
    {
        if(rewritten
           && !RestoreBackingBpm(set_json, sizeof(set_json),
                                 set_json_length, backup))
            uncertain = true;
        set_json[set_json_length] = '\0';
        storage_error.store(true, std::memory_order_release);
        if(uncertain)
        {
            set_valid.store(false, std::memory_order_release);
            bpm_set_generation.fetch_add(1, std::memory_order_acq_rel);
            PublishSelectedSong(-1, true);
        }
    }
    AcknowledgeBpmSave(revision, success, uncertain);
}

static void MarkSettingsDirty()
{
    settings_revision.fetch_add(1, std::memory_order_relaxed);
    settings_changed_at.store(System::GetNow(), std::memory_order_relaxed);
    settings_dirty.store(true, std::memory_order_release);
}

static bool SaveSettings()
{
    BackingSettings snapshot = {};
    uint32_t revision = 0;
    __disable_irq();
    revision = settings_revision.load(std::memory_order_relaxed);
    for(size_t i = 0; i < kBackingLevelCount; ++i)
        snapshot.levels[i] = level_steps[i];
    __enable_irq();
    snapshot.generation = settings_generation + 1u;
    size_t settings_length = 0;
    if(!EncodeBackingSettings(snapshot, settings_bytes,
                              sizeof(settings_bytes), settings_length))
        return false;

    const int target_slot = active_settings_slot == 0 ? 1 : 0;
    const char *temporary = target_slot == 0
                                ? "BACKING-TRACKS/LEVEL0.TMP"
                                : "BACKING-TRACKS/LEVEL1.TMP";
    const char *destination = target_slot == 0
                                  ? "BACKING-TRACKS/LEVEL0.json"
                                  : "BACKING-TRACKS/LEVEL1.json";
    UINT bytes_written = 0;
    if(f_open(&settings_file, temporary, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK)
        return false;
    bool success = f_write(&settings_file, settings_bytes,
                           static_cast<UINT>(settings_length), &bytes_written)
                       == FR_OK
                   && bytes_written == settings_length
                   && f_sync(&settings_file) == FR_OK;
    if(f_close(&settings_file) != FR_OK)
        success = false;
    if(!success)
        return false;

    BackingSettings verified = {};
    if(f_open(&settings_file, temporary, FA_READ) != FR_OK)
        return false;
    UINT bytes_read = 0;
    const FSIZE_t verify_size = f_size(&settings_file);
    success = verify_size > 0 && verify_size <= kBackingSettingsMaxBytes
              && f_read(&settings_file, settings_verify_bytes,
                        static_cast<UINT>(verify_size), &bytes_read)
                  == FR_OK
              && bytes_read == verify_size
              && DecodeBackingSettings(settings_verify_bytes, bytes_read,
                                       verified)
              && verified.generation == snapshot.generation;
    if(f_close(&settings_file) != FR_OK)
        success = false;
    if(!success)
        return false;

    f_unlink(destination);
    if(f_rename(temporary, destination) != FR_OK)
        return false;
    settings_generation = snapshot.generation;
    active_settings_slot = target_slot;
    settings_missing.store(false, std::memory_order_release);
    if(settings_revision.load(std::memory_order_relaxed) == revision)
        settings_dirty.store(false, std::memory_order_release);
    return true;
}

static void ServiceSettings()
{
    if(!settings_dirty.load(std::memory_order_acquire)
       || editor_upload_active.load(std::memory_order_acquire)
       || transport.GetState() != BackingTransport::State::Stopped
       || disk_status(0) != RES_OK)
        return;
    if(System::GetNow() - settings_changed_at.load(std::memory_order_relaxed)
       < 500)
        return;
    __disable_irq();
    const bool can_save
        = transport.GetState() == BackingTransport::State::Stopped;
    if(can_save)
        settings_saving.store(true, std::memory_order_release);
    __enable_irq();
    if(!can_save)
        return;
    if(!SaveSettings())
        settings_error.store(true, std::memory_order_release);
    else
        settings_error.store(false, std::memory_order_release);
    settings_saving.store(false, std::memory_order_release);
}

static void CloseWave()
{
    if(wave_open)
    {
        f_close(&wave_file);
        wave_open = false;
    }
    wave_eof = false;
    wave_frames_read = 0;
    wave_file_bytes = 0;
}

static bool OpenSelectedWave()
{
    const int index = SelectedSongIndex();
    if(!set_valid.load(std::memory_order_acquire) || index < 0
       || static_cast<size_t>(index) >= backing_set.count
    || !ResolveWavePath(backing_set.songs[index].file)
    || f_open(&wave_file, wave_path, FA_READ) != FR_OK)
        return false;
    const FSIZE_t size = f_size(&wave_file);
    if(size > UINT32_MAX
       || !ParseBackingWav(ReadWaveAt, &wave_file, static_cast<uint32_t>(size),
                           backing_set.songs[index].first_downbeat_ms,
                           wave_info))
    {
        f_close(&wave_file);
        return false;
    }
    wave_file_bytes = static_cast<uint32_t>(size);
    if(f_lseek(&wave_file, wave_info.data_offset) != FR_OK)
    {
        f_close(&wave_file);
        return false;
    }
    wave_open = true;
    wave_eof = false;
    wave_frames_read = 0;
    return true;
}

static bool PreflightSet(const BackingSet &candidate)
{
    for(size_t index = 0; index < candidate.count; ++index)
    {
        failed_song.store(static_cast<int>(index), std::memory_order_release);
        if(!ResolveWavePath(candidate.songs[index].file)
           || f_open(&wave_file, wave_path, FA_READ) != FR_OK)
            return false;
        const FSIZE_t size = f_size(&wave_file);
        BackingWavInfo info = {};
        const bool valid
            = size <= UINT32_MAX
              && ParseBackingWav(
                  ReadWaveAt, &wave_file, static_cast<uint32_t>(size),
                  candidate.songs[index].first_downbeat_ms, info);
        f_close(&wave_file);
        if(!valid)
            return false;
    }
    failed_song.store(-1, std::memory_order_release);
    return candidate.count != 0;
}

static bool PreflightSet()
{
    return PreflightSet(backing_set);
}

static bool EditorCurrentSetInfo(uint32_t &revision, uint32_t &length)
{
    revision = 0;
    length = 0;
    if(disk_status(0) != RES_OK)
        return false;
    const FRESULT opened
        = f_open(&set_file, "BACKING-TRACKS/set.json", FA_READ);
    if(opened == FR_NO_FILE)
        return true;
    if(opened != FR_OK)
        return false;

    const FSIZE_t file_size = f_size(&set_file);
    if(file_size > 0x1fffffu)
    {
        f_close(&set_file);
        return false;
    }

    uint32_t crc = 0xffffffffu;
    size_t remaining = static_cast<size_t>(file_size);
    while(remaining > 0)
    {
        const UINT chunk = static_cast<UINT>(
            remaining < sizeof(read_buffer) ? remaining : sizeof(read_buffer));
        UINT bytes_read = 0;
        if(f_read(&set_file, read_buffer, chunk, &bytes_read) != FR_OK
           || bytes_read != chunk)
        {
            f_close(&set_file);
            return false;
        }
        const uint8_t *bytes
            = reinterpret_cast<const uint8_t *>(read_buffer);
        for(UINT i = 0; i < bytes_read; ++i)
        {
            crc ^= bytes[i];
            for(uint8_t bit = 0; bit < 8; ++bit)
                crc = (crc & 1u) != 0
                          ? (crc >> 1u) ^ 0xedb88320u
                          : crc >> 1u;
        }
        remaining -= bytes_read;
    }
    if(f_close(&set_file) != FR_OK)
        return false;
    revision = ~crc;
    length = static_cast<uint32_t>(file_size);
    return true;
}

static bool EditorParseCurrentSet(uint32_t length)
{
    if(length == 0 || length > kBackingMaxSetBytes
       || editor_transaction_active.load(std::memory_order_acquire)
       || f_open(&set_file, "BACKING-TRACKS/set.json", FA_READ) != FR_OK)
        return false;
    const FSIZE_t file_size = f_size(&set_file);
    UINT bytes_read = 0;
    const bool read_ok
        = file_size == length
          && f_read(&set_file, editor_candidate_json, length, &bytes_read)
                 == FR_OK
          && bytes_read == length;
    const bool close_ok = f_close(&set_file) == FR_OK;
    if(!read_ok || !close_ok)
        return false;
    editor_candidate_json[length] = '\0';
    return ParseBackingSet(editor_candidate_json, length,
                           editor_candidate_set);
}

static bool EditorBackupPresent()
{
    const FRESULT opened
        = f_open(&set_file, "BACKING-TRACKS/set.json.BAK", FA_READ);
    if(opened != FR_OK)
        return false;
    return f_close(&set_file) == FR_OK;
}

static bool EditorIsWaveName(const char *name, size_t length);

static bool EditorUploadIsSafeName(const char *name, size_t length)
{
    if(length < 5 || length > kEditorUploadNameMax
       || !EditorIsWaveName(name, length))
        return false;
    return length + sizeof("TRACKS/") - 1 <= kBackingMaxPath;
}

static bool EditorEnsureTrackDirectory()
{
    DIR directory = {};
    FRESULT result = f_opendir(&directory, "BACKING-TRACKS/TRACKS");
    if(result == FR_OK)
        return f_closedir(&directory) == FR_OK;
    if(result != FR_NO_PATH && result != FR_NO_FILE)
        return false;

    result = f_mkdir("BACKING-TRACKS");
    if(result != FR_OK && result != FR_EXIST)
        return false;
    result = f_mkdir("BACKING-TRACKS/TRACKS");
    return result == FR_OK || result == FR_EXIST;
}

static bool EditorCancelUpload(bool remove_temporary)
{
    bool success = true;
    if(editor_upload_file_open)
    {
        if(f_close(&editor_upload_file) != FR_OK)
            success = false;
        editor_upload_file_open = false;
    }
    editor_upload_active.store(false, std::memory_order_release);
    editor_upload_expected_size = 0;
    editor_upload_expected_crc = 0;
    editor_upload_received = 0;
    editor_upload_path[0] = '\0';
    if(remove_temporary && disk_status(0) == RES_OK)
    {
        const FRESULT result = f_unlink(kEditorUploadTemporary);
        if(result != FR_OK && result != FR_NO_FILE)
            success = false;
    }
    if(!success)
        storage_error.store(true, std::memory_order_release);
    return success;
}

static void EditorCrc32Update(uint32_t &crc,
                              const uint8_t *bytes,
                              size_t length)
{
    for(size_t i = 0; i < length; ++i)
    {
        crc ^= bytes[i];
        for(uint8_t bit = 0; bit < 8; ++bit)
            crc = (crc & 1u) != 0
                      ? (crc >> 1u) ^ 0xedb88320u
                      : crc >> 1u;
    }
}

static bool EditorCheckFinalFileExists(const char *path, bool &exists)
{
    exists = false;
    const FRESULT opened = f_open(&set_file, path, FA_READ);
    if(opened == FR_NO_FILE)
        return true;
    if(opened != FR_OK)
        return false;
    exists = true;
    return f_close(&set_file) == FR_OK;
}

static BackingEditorResult EditorFinishUpload(uint8_t &detail)
{
    detail = 0;
    if(!editor_upload_active.load(std::memory_order_acquire)
       || editor_upload_received != editor_upload_expected_size)
        return BackingEditorResult::Invalid;
    if(transport.GetState() != BackingTransport::State::Stopped
       || close_file_request.load(std::memory_order_acquire) || wave_open
       || disk_status(0) != RES_OK)
        return BackingEditorResult::Busy;

    const bool synced = f_sync(&editor_upload_file) == FR_OK;
    const bool closed = f_close(&editor_upload_file) == FR_OK;
    editor_upload_file_open = false;
    if(!synced || !closed)
    {
        EditorCancelUpload(true);
        return BackingEditorResult::UploadError;
    }
    if(f_open(&editor_upload_file, kEditorUploadTemporary, FA_READ) != FR_OK)
    {
        EditorCancelUpload(true);
        return BackingEditorResult::UploadError;
    }
    editor_upload_file_open = true;
    if(f_size(&editor_upload_file) != editor_upload_expected_size)
    {
        EditorCancelUpload(true);
        return BackingEditorResult::UploadError;
    }

    uint32_t crc = 0xffffffffu;
    size_t remaining = editor_upload_expected_size;
    while(remaining > 0)
    {
        const UINT chunk = static_cast<UINT>(
            remaining < sizeof(read_buffer) ? remaining : sizeof(read_buffer));
        UINT bytes_read = 0;
        if(f_read(&editor_upload_file, read_buffer, chunk, &bytes_read) != FR_OK
           || bytes_read != chunk)
        {
            EditorCancelUpload(true);
            return BackingEditorResult::UploadError;
        }
        EditorCrc32Update(
            crc, reinterpret_cast<const uint8_t *>(read_buffer), bytes_read);
        remaining -= bytes_read;
    }
    if((~crc) != editor_upload_expected_crc)
    {
        detail = 127;
        EditorCancelUpload(true);
        return BackingEditorResult::UploadError;
    }

    BackingWavInfo info = {};
    if(!ParseBackingWav(ReadWaveAt, &editor_upload_file,
                        editor_upload_expected_size, 0, info))
    {
        detail = 127;
        EditorCancelUpload(true);
        return BackingEditorResult::Invalid;
    }
    if(f_close(&editor_upload_file) != FR_OK)
    {
        editor_upload_file_open = false;
        EditorCancelUpload(true);
        return BackingEditorResult::UploadError;
    }
    editor_upload_file_open = false;

    bool exists = false;
    if(!EditorCheckFinalFileExists(editor_upload_path, exists))
    {
        EditorCancelUpload(true);
        return BackingEditorResult::UploadError;
    }
    if(exists)
    {
        EditorCancelUpload(true);
        return BackingEditorResult::FileExists;
    }
    if(f_rename(kEditorUploadTemporary, editor_upload_path) != FR_OK)
    {
        EditorCancelUpload(true);
        return BackingEditorResult::UploadError;
    }
    EditorCancelUpload(false);
    return BackingEditorResult::Ok;
}

static bool EditorQueueResponse(const BackingEditorFrame &request,
                               BackingEditorResult result,
                               const uint8_t *payload,
                               size_t payload_length)
{
    if(editor_tx_pending || payload_length + 1 > kBackingEditorMaxPayload
       || (payload_length != 0 && payload == NULL))
        return false;

    uint8_t response_payload[kBackingEditorMaxPayload];
    response_payload[0] = static_cast<uint8_t>(result);
    for(size_t i = 0; i < payload_length; ++i)
        response_payload[i + 1] = payload[i];
    size_t frame_length = 0;
    if(!EncodeBackingEditorFrame(
           request.command | kBackingEditorResponseBit, request.sequence,
           response_payload, payload_length + 1, editor_tx_buffer + 1,
           kBackingEditorMaxFrameBytes, frame_length))
        return false;
    editor_tx_buffer[0] = 0xf0;
    editor_tx_buffer[frame_length + 1] = 0xf7;
    editor_tx_length = frame_length + 2;
    editor_tx_pending = true;
    return true;
}

static bool EditorReadToken(const BackingEditorFrame &request,
                            uint16_t &token)
{
    if(request.payload_length < 2)
        return false;
    size_t offset = 0;
    uint32_t value = 0;
    if(!BackingEditorRead7(request.payload, request.payload_length, offset,
                           value, 2))
        return false;
    token = static_cast<uint16_t>(value);
    return editor_session_active && token == editor_session_id
           && System::GetNow() - editor_last_activity < 30000u;
}

static bool EditorIsSafeFileName(const char *name, size_t length)
{
    if(name == NULL || length == 0
       || (length == 1 && name[0] == '.')
       || (length == 2 && name[0] == '.' && name[1] == '.')
       || name[length - 1] == '.' || name[length - 1] == ' ')
        return false;
    for(size_t i = 0; i < length; ++i)
    {
        const unsigned char ch = static_cast<unsigned char>(name[i]);
        if(ch < 0x20 || ch > 0x7e || ch == '/' || ch == '\\' || ch == ':'
           || ch == '"' || ch == '*' || ch == '?' || ch == '<' || ch == '>'
           || ch == '|')
            return false;
    }
    return true;
}

static bool EditorIsWaveName(const char *name, size_t length)
{
    if(length < 5 || !EditorIsSafeFileName(name, length))
        return false;
    const size_t extension = length - 4;
    if(name[extension] != '.'
       || (name[extension + 1] != 'w' && name[extension + 1] != 'W')
       || (name[extension + 2] != 'a' && name[extension + 2] != 'A')
       || (name[extension + 3] != 'v' && name[extension + 3] != 'V'))
        return false;
    return true;
}

static bool EditorScanTrackDirectory(const char *disk_path,
                                     const char *relative_directory,
                                     size_t relative_length,
                                     size_t depth,
                                     size_t &scanned)
{
    DIR directory = {};
    FRESULT result = f_opendir(&directory, disk_path);
    if(result == FR_NO_PATH || result == FR_NO_FILE)
        return true;
    if(result != FR_OK)
        return false;

    bool reached_end = false;
    for(; scanned < kEditorDirectoryEntryLimit; )
    {
        FILINFO info = {};
        result = f_readdir(&directory, &info);
        if(result != FR_OK)
            break;
        if(info.fname[0] == '\0')
        {
            reached_end = true;
            break;
        }
        ++scanned;
        const size_t name_length = strlen(info.fname);
        if((info.fattrib & AM_DIR) != 0)
        {
            if(!EditorIsSafeFileName(info.fname, name_length))
                continue;
            if(depth >= 8)
            {
                editor_track_cache_overflow = true;
                result = FR_INVALID_PARAMETER;
                break;
            }
            const size_t child_relative_length
                = relative_length + name_length + 1;
            const size_t disk_length = strlen(disk_path);
            if(child_relative_length >= kBackingMaxPath
               || disk_length + name_length + 2
                      >= kBackingMaxPath + sizeof(kBackingDirectory))
                continue;
            char child_relative[kBackingMaxPath + 1] = {};
            char child_disk[kBackingMaxPath + sizeof(kBackingDirectory)] = {};
            memcpy(child_relative, relative_directory, relative_length);
            memcpy(child_relative + relative_length, info.fname, name_length);
            child_relative[relative_length + name_length] = '/';
            memcpy(child_disk, disk_path, disk_length);
            child_disk[disk_length] = '/';
            memcpy(child_disk + disk_length + 1, info.fname, name_length);
            if(!EditorScanTrackDirectory(child_disk, child_relative,
                                         child_relative_length, depth + 1,
                                         scanned))
            {
                result = FR_INVALID_PARAMETER;
                break;
            }
            continue;
        }
        if(!EditorIsWaveName(info.fname, name_length))
            continue;
        const size_t path_length = relative_length + name_length;
        if(path_length > kBackingMaxPath)
            continue;
        if(editor_track_count >= kEditorTrackListLimit)
        {
            editor_track_cache_overflow = true;
            result = FR_INVALID_PARAMETER;
            break;
        }
        char *path = editor_track_paths[editor_track_count];
        memcpy(path, relative_directory, relative_length);
        memcpy(path + relative_length, info.fname, name_length);
        path[path_length] = '\0';
        ++editor_track_count;
    }
    if(result == FR_OK && !reached_end
       && scanned >= kEditorDirectoryEntryLimit)
    {
        editor_track_cache_overflow = true;
        result = FR_INVALID_PARAMETER;
    }
    const FRESULT closed = f_closedir(&directory);
    return result == FR_OK && closed == FR_OK && reached_end;
}

static bool EditorBuildTrackCache()
{
    editor_track_cache_overflow = false;
    editor_track_count = 0;
    static const char disk_root[] = "BACKING-TRACKS/TRACKS";
    static const char relative_root[] = "TRACKS/";
    size_t scanned = 0;
    editor_track_cache_valid
        = EditorScanTrackDirectory(disk_root, relative_root,
                                   sizeof(relative_root) - 1, 0, scanned)
          && !editor_track_cache_overflow;
    return editor_track_cache_valid;
}

static bool EditorTrackAtIndex(uint32_t wanted,
                               uint32_t &count,
                               char *path,
                               uint8_t &path_length)
{
    if(!editor_track_cache_valid && !EditorBuildTrackCache())
        return false;
    count = static_cast<uint32_t>(editor_track_count);
    path_length = 0;
    if(wanted >= editor_track_count)
        return true;
    const size_t length = strlen(editor_track_paths[wanted]);
    memcpy(path, editor_track_paths[wanted], length + 1);
    path_length = static_cast<uint8_t>(length);
    return true;
}

static uint8_t EditorTransportState()
{
    switch(transport.GetState())
    {
        case BackingTransport::State::Stopped: return 0;
        case BackingTransport::State::Playing: return 1;
        case BackingTransport::State::Paused: return 2;
        case BackingTransport::State::Loading:
        case BackingTransport::State::Ready: return 3;
        case BackingTransport::State::PendingResume: return 4;
        case BackingTransport::State::Error: return 5;
    }
    return 5;
}

static bool EditorStorageBusy()
{
    return transport.GetState() != BackingTransport::State::Stopped
           || close_file_request.load(std::memory_order_acquire) || wave_open
           || reload_set_request.load(std::memory_order_acquire)
           || editor_upload_active.load(std::memory_order_acquire)
           || AdvanceEditPending()
           || settings_dirty.load(std::memory_order_acquire)
           || settings_saving.load(std::memory_order_acquire)
           || bpm_request_revision.load(std::memory_order_acquire)
                  != bpm_ack_revision.load(std::memory_order_acquire)
           || bpm_editor.Active();
}

class EditorCommitGuard
{
  public:
    ~EditorCommitGuard() { Release(); }

    bool Acquire()
    {
        bool expected = false;
        if(!editor_committing.compare_exchange_strong(
               expected, true, std::memory_order_acq_rel,
               std::memory_order_acquire))
            return false;
        locked_ = true;
        while(audio_set_readers.load(std::memory_order_acquire) != 0)
            System::DelayUs(10);
        if(EditorStorageBusy() || disk_status(0) != RES_OK)
        {
            Release();
            return false;
        }
        return true;
    }

    void Release()
    {
        if(locked_)
        {
            editor_committing.store(false, std::memory_order_release);
            locked_ = false;
        }
    }

  private:
    bool locked_ = false;
};

static void EditorCancelTransaction()
{
    editor_candidate_valid = false;
    editor_expected_length = 0;
    editor_received_length = 0;
    editor_candidate_json[0] = '\0';
    editor_transaction_active.store(false, std::memory_order_release);
}

static void EditorHandleRequest(const BackingEditorFrame &request)
{
    uint8_t response[112] = {};
    size_t response_length = 0;
    uint32_t revision = 0;
    uint32_t set_length = 0;
    if(request.command == static_cast<uint8_t>(BackingEditorCommand::Hello))
    {
        if(request.payload_length != 0
           || (editor_session_active
               && System::GetNow() - editor_last_activity < 30000u))
        {
            EditorQueueResponse(request, BackingEditorResult::Busy, NULL, 0);
            return;
        }
        EditorCancelTransaction();
        editor_track_cache_valid = false;
        editor_session_id = static_cast<uint16_t>(
            (System::GetNow() ^ active_set_revision ^ 0x2d31u) & 0x3fffu);
        if(editor_session_id == 0)
            editor_session_id = 1;
        editor_session_active = true;
        editor_last_activity = System::GetNow();
        size_t offset = 0;
        BackingEditorWrite7(editor_session_id, response, sizeof(response),
                            offset, 2);
        BackingEditorWrite7(kBackingMaxSetBytes, response, sizeof(response),
                            offset, 3);
        response[offset++] = static_cast<uint8_t>(kEditorUploadChunkBytes);
        BackingEditorWrite7(0x000fu, response, sizeof(response), offset, 2);
        EditorQueueResponse(request, BackingEditorResult::Ok, response, offset);
        return;
    }

    uint16_t token = 0;
    if(!EditorReadToken(request, token))
    {
        EditorQueueResponse(request, BackingEditorResult::SessionExpired,
                            NULL, 0);
        return;
    }
    editor_last_activity = System::GetNow();
    size_t offset = 2;

    switch(static_cast<BackingEditorCommand>(request.command))
    {
        case BackingEditorCommand::Status:
        {
            if(request.payload_length != 2)
            {
                EditorQueueResponse(request, BackingEditorResult::Invalid,
                                    NULL, 0);
                return;
            }
            const bool present = disk_status(0) == RES_OK;
            const bool stopped
                = transport.GetState() == BackingTransport::State::Stopped;
            if(present && stopped
               && !EditorCurrentSetInfo(revision, set_length))
            {
                EditorQueueResponse(request, BackingEditorResult::Error,
                                    NULL, 0);
                return;
            }
            if(present && !stopped)
            {
                revision = active_set_revision;
                set_length = static_cast<uint32_t>(set_json_length);
            }
            bool valid
                = present && set_valid.load(std::memory_order_acquire)
                  && revision == active_set_revision;
            if(present && stopped && !valid)
                valid = EditorParseCurrentSet(set_length);
            response[response_length++] = EditorTransportState();
            uint8_t flags = 0;
            if(valid)
                flags |= 1u;
            if(present)
                flags |= 2u;
            if(editor_transaction_active.load(std::memory_order_acquire))
                flags |= 8u;
            flags |= 4u;
            if(present && stopped && EditorBackupPresent())
                flags |= 16u;
            if(editor_upload_active.load(std::memory_order_acquire))
                flags |= 32u;
            response[response_length++] = flags;
            BackingEditorWrite7(revision, response, sizeof(response),
                                response_length, 5);
            BackingEditorWrite7(set_length, response, sizeof(response),
                                response_length, 3);
            BackingEditorWrite7(kBackingMaxSetBytes, response,
                                sizeof(response), response_length, 3);
            EditorQueueResponse(request, BackingEditorResult::Ok, response,
                                response_length);
            return;
        }
        case BackingEditorCommand::ReadSet:
        {
            uint32_t requested_offset = 0;
            uint32_t requested_length = 0;
            if(transport.GetState() != BackingTransport::State::Stopped
               || editor_upload_active.load(std::memory_order_acquire))
            {
                EditorQueueResponse(request, BackingEditorResult::Busy, NULL,
                                    0);
                return;
            }
            if(request.payload_length != 6
               || !BackingEditorRead7(request.payload,
                                      request.payload_length, offset,
                                      requested_offset, 3)
               || !BackingEditorRead7(request.payload,
                                      request.payload_length, offset,
                                      requested_length, 1)
               || requested_length == 0 || requested_length > 80
               || !EditorCurrentSetInfo(revision, set_length)
               || set_length > kBackingMaxSetBytes
               || requested_offset >= set_length)
            {
                EditorQueueResponse(request, BackingEditorResult::NotFound,
                                    NULL, 0);
                return;
            }
            if(f_open(&set_file, "BACKING-TRACKS/set.json", FA_READ) != FR_OK)
            {
                EditorQueueResponse(request, BackingEditorResult::Error,
                                    NULL, 0);
                return;
            }
            if(f_lseek(&set_file, requested_offset) != FR_OK)
            {
                f_close(&set_file);
                EditorQueueResponse(request, BackingEditorResult::Error,
                                    NULL, 0);
                return;
            }
            const size_t amount
                = (set_length - requested_offset) < requested_length
                      ? set_length - requested_offset
                      : requested_length;
            UINT bytes_read = 0;
            const bool read_ok
                = f_read(&set_file, response + 11,
                         static_cast<UINT>(amount), &bytes_read) == FR_OK
                  && bytes_read == amount;
            const bool close_ok = f_close(&set_file) == FR_OK;
            if(!read_ok || !close_ok)
            {
                EditorQueueResponse(request, BackingEditorResult::Error,
                                    NULL, 0);
                return;
            }
            BackingEditorWrite7(revision, response, sizeof(response),
                                response_length, 5);
            BackingEditorWrite7(set_length, response, sizeof(response),
                                response_length, 3);
            BackingEditorWrite7(requested_offset, response,
                                sizeof(response), response_length, 3);
            response_length += amount;
            EditorQueueResponse(request, BackingEditorResult::Ok, response,
                                response_length);
            return;
        }
        case BackingEditorCommand::ListTracks:
        {
            uint32_t index = 0;
            uint32_t chunk_offset = 0;
            if(transport.GetState() != BackingTransport::State::Stopped
               || editor_upload_active.load(std::memory_order_acquire))
            {
                EditorQueueResponse(request, BackingEditorResult::Busy, NULL,
                                    0);
                return;
            }
            if(request.payload_length != 5
               || !BackingEditorRead7(request.payload,
                                      request.payload_length, offset, index, 2)
               || !BackingEditorRead7(request.payload,
                                      request.payload_length, offset,
                                      chunk_offset, 1)
               || chunk_offset > 127)
            {
                EditorQueueResponse(request, BackingEditorResult::Invalid,
                                    NULL, 0);
                return;
            }
            if(index == 0 && chunk_offset == 0)
                editor_track_cache_valid = false;
            char path[kBackingMaxPath + 1] = {};
            uint8_t path_length = 0;
            uint32_t count = 0;
            if(!EditorTrackAtIndex(index, count, path, path_length))
            {
                if(editor_track_cache_overflow)
                {
                    response[0] = 1;
                    EditorQueueResponse(request,
                                        BackingEditorResult::Unsupported,
                                        response, 1);
                }
                else
                    EditorQueueResponse(request, BackingEditorResult::Error,
                                        NULL, 0);
                return;
            }
            BackingEditorWrite7(count, response, sizeof(response),
                                response_length, 2);
            response[response_length++] = path_length;
            response[response_length++] = static_cast<uint8_t>(chunk_offset);
            if(path_length != 0 && chunk_offset < path_length)
            {
                const size_t amount
                    = path_length - chunk_offset < 100
                          ? path_length - chunk_offset
                          : 100;
                memcpy(response + response_length, path + chunk_offset,
                       amount);
                response_length += amount;
            }
            EditorQueueResponse(request, BackingEditorResult::Ok, response,
                                response_length);
            return;
        }
        case BackingEditorCommand::BeginSet:
        {
            uint32_t expected_revision = 0;
            uint32_t expected_length = 0;
            if(request.payload_length != 10
               || !BackingEditorRead7(request.payload,
                                      request.payload_length, offset,
                                      expected_revision, 5)
               || !BackingEditorRead7(request.payload,
                                      request.payload_length, offset,
                                      expected_length, 3)
               || expected_length == 0
               || expected_length > kBackingMaxSetBytes)
            {
                EditorQueueResponse(request, BackingEditorResult::Invalid,
                                    NULL, 0);
                return;
            }
            if(editor_transaction_active.load(std::memory_order_acquire)
               || EditorStorageBusy() || disk_status(0) != RES_OK)
            {
                EditorQueueResponse(request, BackingEditorResult::Busy, NULL,
                                    0);
                return;
            }
            if(!EditorCurrentSetInfo(revision, set_length))
            {
                EditorQueueResponse(request, BackingEditorResult::Error,
                                    NULL, 0);
                return;
            }
            if(revision != expected_revision)
            {
                EditorQueueResponse(request, BackingEditorResult::Stale, NULL,
                                    0);
                return;
            }
            editor_base_revision = revision;
            editor_expected_length = expected_length;
            editor_received_length = 0;
            editor_candidate_valid = false;
            editor_candidate_json[0] = '\0';
            editor_transaction_active.store(true, std::memory_order_release);
            EditorQueueResponse(request, BackingEditorResult::Ok, NULL, 0);
            return;
        }
        case BackingEditorCommand::WriteSet:
        {
            uint32_t write_offset = 0;
            const size_t chunk_length = request.payload_length >= 6
                                            ? request.payload_length - 5
                                            : 0;
            if(transport.GetState() != BackingTransport::State::Stopped)
            {
                EditorQueueResponse(request, BackingEditorResult::Busy, NULL,
                                    0);
                return;
            }
            if(!editor_transaction_active.load(std::memory_order_acquire)
               || request.payload_length < 6
               || !BackingEditorRead7(request.payload,
                                      request.payload_length, offset,
                                      write_offset, 3)
               || write_offset != editor_received_length
               || chunk_length > 80
               || chunk_length > editor_expected_length - editor_received_length)
            {
                EditorQueueResponse(request, BackingEditorResult::Invalid,
                                    NULL, 0);
                return;
            }
            memcpy(editor_candidate_json + editor_received_length,
                   request.payload + offset, chunk_length);
            editor_received_length += chunk_length;
            editor_candidate_valid = false;
            EditorQueueResponse(request, BackingEditorResult::Ok, NULL, 0);
            return;
        }
        case BackingEditorCommand::ValidateSet:
        {
            if(request.payload_length != 2
               || !editor_transaction_active.load(std::memory_order_acquire)
               || editor_received_length != editor_expected_length
               || EditorStorageBusy() || disk_status(0) != RES_OK)
            {
                EditorQueueResponse(request, BackingEditorResult::Busy, NULL,
                                    0);
                return;
            }
            editor_candidate_json[editor_expected_length] = '\0';
            if(!ParseBackingSet(editor_candidate_json, editor_expected_length,
                                editor_candidate_set))
            {
                response[0] = 127;
                EditorQueueResponse(request, BackingEditorResult::Invalid,
                                    response, 1);
                return;
            }
            if(!PreflightSet(editor_candidate_set))
            {
                response[0] = failed_song.load(std::memory_order_acquire) < 0
                                  ? 127
                                  : static_cast<uint8_t>(
                                        failed_song.load(
                                            std::memory_order_acquire));
                EditorQueueResponse(request, BackingEditorResult::Invalid,
                                    response, 1);
                return;
            }
            editor_candidate_valid = true;
            EditorQueueResponse(request, BackingEditorResult::Ok, NULL, 0);
            return;
        }
        case BackingEditorCommand::CommitSet:
        {
            if(request.payload_length != 2
               || !editor_transaction_active.load(std::memory_order_acquire)
               || !editor_candidate_valid)
            {
                EditorQueueResponse(request, BackingEditorResult::Invalid,
                                    NULL, 0);
                return;
            }
            if(EditorStorageBusy() || disk_status(0) != RES_OK)
            {
                EditorQueueResponse(request, BackingEditorResult::Busy, NULL,
                                    0);
                return;
            }
            EditorCommitGuard commit_guard;
            if(!commit_guard.Acquire())
            {
                EditorQueueResponse(request, BackingEditorResult::Busy, NULL,
                                    0);
                return;
            }
            if(!EditorCurrentSetInfo(revision, set_length))
            {
                EditorQueueResponse(request, BackingEditorResult::Error,
                                    NULL, 0);
                return;
            }
            if(revision != editor_base_revision)
            {
                EditorQueueResponse(request, BackingEditorResult::Stale, NULL,
                                    0);
                return;
            }
            if(!ParseBackingSet(editor_candidate_json,
                                editor_expected_length,
                                editor_candidate_set)
               || !PreflightSet(editor_candidate_set))
            {
                editor_candidate_valid = false;
                response[0] = failed_song.load(std::memory_order_acquire) < 0
                                  ? 127
                                  : static_cast<uint8_t>(
                                        failed_song.load(
                                            std::memory_order_acquire));
                EditorQueueResponse(request, BackingEditorResult::Invalid,
                                    response, 1);
                return;
            }

            const SetSaveResult save_result
                = SaveSetJson(editor_candidate_json, editor_expected_length);
            if(save_result != SetSaveResult::Success)
            {
                if(save_result == SetSaveResult::CommitUncertain)
                {
                    set_valid.store(false, std::memory_order_release);
                    bpm_set_generation.fetch_add(1, std::memory_order_acq_rel);
                    PublishSelectedSong(-1, true);
                    storage_error.store(true, std::memory_order_release);
                    response[0] = 1;
                    EditorQueueResponse(request, BackingEditorResult::Error,
                                        response, 1);
                }
                else if(EditorBackupPresent())
                {
                    response[0] = 2;
                    EditorQueueResponse(request, BackingEditorResult::Error,
                                        response, 1);
                }
                else
                    EditorQueueResponse(request, BackingEditorResult::Error,
                                        NULL, 0);
                return;
            }

            set_valid.store(false, std::memory_order_release);
            PublishSelectedSong(-1, true);
            CloseWave();
            playback_ring.Reset();
            memcpy(set_json, editor_candidate_json, editor_expected_length);
            set_json[editor_expected_length] = '\0';
            set_json_length = editor_expected_length;
            backing_set = editor_candidate_set;
            active_set_revision = BackingEditorCrc32(
                reinterpret_cast<const uint8_t *>(set_json), set_json_length);
            bpm_set_generation.fetch_add(1, std::memory_order_acq_rel);
            failed_song.store(-1, std::memory_order_release);
            reload_set_request.store(false, std::memory_order_release);
            PublishSelectedSong(0, true);
            set_valid.store(true, std::memory_order_release);
            storage_error.store(false, std::memory_order_release);
            EditorCancelTransaction();
            EditorQueueResponse(request, BackingEditorResult::Ok, NULL, 0);
            return;
        }
        case BackingEditorCommand::UploadBegin:
        {
            uint32_t file_size = 0;
            uint32_t file_crc = 0;
            if(request.payload_length < 13
               || !BackingEditorRead7(request.payload,
                                      request.payload_length, offset,
                                      file_size, 5)
               || !BackingEditorRead7(request.payload,
                                      request.payload_length, offset,
                                      file_crc, 5)
               || offset >= request.payload_length)
            {
                EditorQueueResponse(request, BackingEditorResult::Invalid,
                                    NULL, 0);
                return;
            }
            const size_t name_length = request.payload[offset++];
            if(name_length == 0 || name_length > kEditorUploadNameMax
               || request.payload_length != offset + name_length
               || file_size < 44 || file_size > kEditorMaxUploadBytes)
            {
                EditorQueueResponse(request, BackingEditorResult::Invalid,
                                    NULL, 0);
                return;
            }
            char name[kEditorUploadNameMax + 1] = {};
            memcpy(name, request.payload + offset, name_length);
            name[name_length] = '\0';
            if(!EditorUploadIsSafeName(name, name_length))
            {
                EditorQueueResponse(request, BackingEditorResult::Invalid,
                                    NULL, 0);
                return;
            }
            if(editor_transaction_active.load(std::memory_order_acquire)
               || EditorStorageBusy() || disk_status(0) != RES_OK)
            {
                EditorQueueResponse(request, BackingEditorResult::Busy, NULL,
                                    0);
                return;
            }
            static const char relative_prefix[] = "TRACKS/";
            const size_t relative_length
                = sizeof(relative_prefix) - 1 + name_length;
            memcpy(editor_upload_path, kBackingDirectory,
                   sizeof(kBackingDirectory) - 1);
            memcpy(editor_upload_path + sizeof(kBackingDirectory) - 1,
                   relative_prefix, sizeof(relative_prefix) - 1);
            memcpy(editor_upload_path + sizeof(kBackingDirectory) - 1
                       + sizeof(relative_prefix) - 1,
                   name, name_length);
            editor_upload_path[sizeof(kBackingDirectory) - 1
                               + relative_length]
                = '\0';

            bool destination_exists = false;
            if(!EditorCheckFinalFileExists(editor_upload_path,
                                           destination_exists))
            {
                EditorQueueResponse(request, BackingEditorResult::UploadError,
                                    NULL, 0);
                return;
            }
            if(destination_exists)
            {
                EditorQueueResponse(request, BackingEditorResult::FileExists,
                                    NULL, 0);
                return;
            }
            if(!EditorEnsureTrackDirectory())
            {
                EditorQueueResponse(request, BackingEditorResult::UploadError,
                                    NULL, 0);
                return;
            }
            const FRESULT stale_file = f_unlink(kEditorUploadTemporary);
            if(stale_file != FR_OK && stale_file != FR_NO_FILE)
            {
                EditorQueueResponse(request, BackingEditorResult::UploadError,
                                    NULL, 0);
                return;
            }
            const bool stale_removed = stale_file == FR_OK;
            if(f_open(&editor_upload_file, kEditorUploadTemporary,
                      FA_WRITE | FA_CREATE_ALWAYS)
               != FR_OK)
            {
                EditorQueueResponse(request, BackingEditorResult::UploadError,
                                    NULL, 0);
                return;
            }
            editor_upload_file_open = true;
            editor_upload_expected_size = file_size;
            editor_upload_expected_crc = file_crc;
            editor_upload_received = 0;
            editor_upload_active.store(true, std::memory_order_release);
            response[response_length++] = stale_removed ? 1u : 0u;
            EditorQueueResponse(request, BackingEditorResult::Ok, response,
                                response_length);
            return;
        }
        case BackingEditorCommand::UploadData:
        {
            uint32_t write_offset = 0;
            if(request.payload_length < 9
               || !editor_upload_active.load(std::memory_order_acquire))
            {
                EditorQueueResponse(request, BackingEditorResult::Busy, NULL,
                                    0);
                return;
            }
            if(transport.GetState() != BackingTransport::State::Stopped
               || close_file_request.load(std::memory_order_acquire))
            {
                EditorQueueResponse(request, BackingEditorResult::Busy, NULL,
                                    0);
                return;
            }
            if(!BackingEditorRead7(request.payload, request.payload_length,
                                   offset, write_offset, 4)
               || offset >= request.payload_length)
            {
                EditorQueueResponse(request, BackingEditorResult::Invalid,
                                    NULL, 0);
                return;
            }
            const size_t chunk_length = request.payload[offset++];
            if(chunk_length == 0 || chunk_length > kEditorUploadChunkBytes
               || write_offset != editor_upload_received
               || chunk_length
                      > editor_upload_expected_size - editor_upload_received
               || !BackingEditorUnpackBytes(
                   request.payload + offset, request.payload_length - offset,
                   editor_upload_bytes, sizeof(editor_upload_bytes),
                   chunk_length))
            {
                EditorQueueResponse(request, BackingEditorResult::Invalid,
                                    NULL, 0);
                return;
            }
            UINT bytes_written = 0;
            if(f_write(&editor_upload_file, editor_upload_bytes,
                       static_cast<UINT>(chunk_length), &bytes_written)
                   != FR_OK
               || bytes_written != chunk_length)
            {
                EditorCancelUpload(true);
                EditorQueueResponse(request, BackingEditorResult::UploadError,
                                    NULL, 0);
                return;
            }
            editor_upload_received
                += static_cast<uint32_t>(chunk_length);
            BackingEditorWrite7(editor_upload_received, response,
                                sizeof(response), response_length, 4);
            EditorQueueResponse(request, BackingEditorResult::Ok, response,
                                response_length);
            return;
        }
        case BackingEditorCommand::UploadCommit:
        {
            if(request.payload_length != 2
               || !editor_upload_active.load(std::memory_order_acquire))
            {
                EditorQueueResponse(request, BackingEditorResult::Invalid,
                                    NULL, 0);
                return;
            }
            uint8_t detail = 0;
            const BackingEditorResult result = EditorFinishUpload(detail);
            if(result == BackingEditorResult::Ok)
                storage_error.store(false, std::memory_order_release);
            else if(result == BackingEditorResult::UploadError)
                storage_error.store(true, std::memory_order_release);
            if(detail != 0)
            {
                response[0] = detail;
                EditorQueueResponse(request, result, response, 1);
            }
            else
                EditorQueueResponse(request, result, NULL, 0);
            return;
        }
        case BackingEditorCommand::UploadCancel:
            if(request.payload_length != 2)
            {
                EditorQueueResponse(request, BackingEditorResult::Invalid,
                                    NULL, 0);
                return;
            }
            EditorQueueResponse(
                request,
                EditorCancelUpload(true) ? BackingEditorResult::Ok
                                         : BackingEditorResult::UploadError,
                NULL, 0);
            return;
        case BackingEditorCommand::Cancel:
            if(request.payload_length != 2)
            {
                EditorQueueResponse(request, BackingEditorResult::Invalid,
                                    NULL, 0);
                return;
            }
            EditorCancelTransaction();
            EditorQueueResponse(request, BackingEditorResult::Ok, NULL, 0);
            return;
        case BackingEditorCommand::Hello:
            break;
    }
    EditorQueueResponse(request, BackingEditorResult::Unsupported, NULL, 0);
}

static void ServiceEditorProtocol()
{
    usb_midi.Listen();
    if(editor_tx_pending)
    {
        if(usb_midi_tx_lock.test_and_set(std::memory_order_acquire))
            return;
        usb_midi.SendMessage(editor_tx_buffer, editor_tx_length);
        usb_midi_tx_lock.clear(std::memory_order_release);
        editor_tx_pending = false;
    }
    if(editor_session_active
       && System::GetNow() - editor_last_activity >= 30000u)
    {
        EditorCancelTransaction();
        EditorCancelUpload(disk_status(0) == RES_OK);
        editor_session_active = false;
    }
    if(!usb_midi.HasEvents())
        return;

    const MidiEvent event = usb_midi.PopEvent();
    if(event.type != SystemCommon || event.sc_type != SystemExclusive)
        return;
    BackingEditorFrame request = {};
    if(!DecodeBackingEditorFrame(event.sysex_data,
                                 event.sysex_message_len, request)
       || request.command >= kBackingEditorResponseBit)
        return;
    EditorHandleRequest(request);
}

static bool ReadWaveChunk()
{
    const uint32_t available = playback_ring.AvailableToWrite();
    const uint32_t remaining = wave_info.frame_count - wave_frames_read;
    uint32_t frames = available < kReadChunkFrames ? available : kReadChunkFrames;
    if(frames > remaining)
        frames = remaining;
    if(frames == 0)
        return true;
    const UINT bytes = frames * wave_info.block_align;
    UINT bytes_read = 0;
    if(f_read(&wave_file, read_buffer, bytes, &bytes_read) != FR_OK
       || bytes_read != bytes)
        return false;
    if(wave_info.channels == 1)
    {
        for(uint32_t frame = frames; frame > 0; --frame)
        {
            const int16_t sample = read_buffer[frame - 1];
            read_buffer[(frame - 1) * 2] = sample;
            read_buffer[(frame - 1) * 2 + 1] = sample;
        }
    }
    if(playback_ring.Push(read_buffer, frames) != frames)
        return false;
    wave_frames_read += frames;
    if(wave_frames_read == wave_info.frame_count)
        wave_eof = true;
    return true;
}

static void ServicePlayback()
{
    if(close_file_request.exchange(false, std::memory_order_acq_rel))
    {
        CloseWave();
        playback_ring.Reset();
    }

    if(finish_request.exchange(false, std::memory_order_acq_rel))
    {
        CloseWave();
        playback_ring.Reset();
        const int current = SelectedSongIndex();
        if(current >= 0 && static_cast<size_t>(current) < backing_set.count)
        {
            const BackingAdvanceDecision decision = BackingAdvanceAtEof(
                backing_set.songs[current].advance,
                static_cast<size_t>(current), backing_set.count);
            if(decision.selected_song != current)
                PublishSelectedSong(decision.selected_song);
            if(decision.begin_load)
                transport.BeginLoad(decision.selected_song);
        }
    }

    const BackingTransport::State state = transport.GetState();
    if(state == BackingTransport::State::Loading && !wave_open)
    {
        playback_ring.Reset();
        if(!OpenSelectedWave())
        {
            failed_song.store(SelectedSongIndex(),
                              std::memory_order_release);
            storage_error.store(true, std::memory_order_release);
            transport.Fail();
            return;
        }
    }

    if(wave_open && !wave_eof
       && state != BackingTransport::State::Stopped
       && state != BackingTransport::State::Error
       && !ReadWaveChunk())
    {
        storage_error.store(true, std::memory_order_release);
        transport.Fail();
        CloseWave();
        return;
    }

    if(transport.GetState() == BackingTransport::State::Loading && wave_open)
    {
        const uint32_t prebuffer
            = wave_info.frame_count < kPrebufferFrames
                  ? wave_info.frame_count
                  : kPrebufferFrames;
        if(playback_ring.AvailableToRead() >= prebuffer || wave_eof)
        {
            transport.SetReady();
            transport.Play();
        }
    }

    if(transport.GetState() == BackingTransport::State::Error)
        CloseWave();
}

static void SetSelectedSong(int song)
{
    if(!set_valid.load(std::memory_order_acquire) || song < 0
       || static_cast<size_t>(song) >= backing_set.count)
        return;
    PublishSelectedSong(song);
    storage_error.store(false, std::memory_order_release);
}

static void PublishBpmFeedback(uint8_t cue = 0)
{
    const bool new_cue = cue != 0;
    if(cue == 0 && bpm_editor.Active() && !bpm_editor.Saving())
    {
        const uint32_t previous
            = bpm_feedback.load(std::memory_order_acquire);
        const uint8_t previous_cue
            = static_cast<uint8_t>((previous >> 9u) & 0x3u);
        const uint32_t cue_until
            = bpm_feedback_until.load(std::memory_order_acquire);
        if(previous_cue == 1
           && static_cast<int32_t>(cue_until - System::GetNow()) > 0)
            cue = previous_cue;
    }
    uint32_t feedback = 0;
    if(bpm_editor.Active())
        feedback |= 1u;
    if(bpm_editor.Saving())
        feedback |= 1u << 1u;
    const uint32_t position
        = static_cast<uint32_t>(bpm_editor.Position());
    feedback |= position << 2u;
    const int selected = SelectedSongIndex();
    if(selected >= 0 && static_cast<size_t>(selected) < backing_set.count)
        feedback |= static_cast<uint32_t>(
                        bpm_editor.SelectedDigit(
                            backing_set.songs[selected].bpm_hundredths))
                    << 5u;
    feedback |= static_cast<uint32_t>(cue) << 9u;
    bpm_feedback.store(feedback, std::memory_order_release);
    if(new_cue)
        bpm_feedback_until.store(System::GetNow() + 300u,
                                 std::memory_order_release);
}

static void PollControls()
{
    if(editor_committing.load(std::memory_order_acquire)
       || editor_upload_active.load(std::memory_order_acquire))
    {
        for(int encoder = 0; encoder < 6; ++encoder)
            hardware.enc[encoder].Increment();
        for(int key = 0; key < kKeyCount; ++key)
            previous_keys[key] = hardware.button_sr.State(kWhiteKeys[key]);
        previous_play
            = hardware.button_sr.State(static_cast<int>(Hardware::SwId::KEY_27));
        previous_stop
            = hardware.button_sr.State(static_cast<int>(Hardware::SwId::KEY_28));
        previous_midi_toggle_key = hardware.button_sr.State(kMidiClockToggleKey);
        previous_advance_toggle_key
            = hardware.button_sr.State(kAdvanceToggleKey);
        return;
    }
    const BackingTransport::State state = transport.GetState();
    const bool stopped = state == BackingTransport::State::Stopped;
    const bool shift_down
        = hardware.button_sr.State(kMidiClockModifierKey);
    bool sampled_white[kKeyCount] = {};
    for(int key = 0; key < kKeyCount; ++key)
        sampled_white[key] = hardware.button_sr.State(kWhiteKeys[key]);
    bool selector_down[5] = {};
    bool any_selector_down = false;
    for(size_t selector = 0; selector < 5; ++selector)
    {
        selector_down[selector]
            = hardware.button_sr.State(kBpmSelectorKeys[selector]);
        any_selector_down = any_selector_down || selector_down[selector];
    }
    const bool midi_key_down = hardware.button_sr.State(kMidiClockToggleKey);
    const bool advance_key_down
        = hardware.button_sr.State(kAdvanceToggleKey);
    const bool play_down
        = hardware.button_sr.State(static_cast<int>(Hardware::SwId::KEY_27));
    const bool stop_down
        = hardware.button_sr.State(static_cast<int>(Hardware::SwId::KEY_28));
    const int page_from_switch = hardware.GetToggleState() ? 0 : 1;
    const bool was_editor_locked = bpm_editor.Active();
    uint8_t editor_cue = 0;
    const uint32_t acknowledged
        = bpm_ack_revision.load(std::memory_order_acquire);
    if(acknowledged != 0 && acknowledged != handled_bpm_ack_revision
       && acknowledged
              == bpm_request_revision.load(std::memory_order_acquire))
    {
        const bool success
            = bpm_ack_success.load(std::memory_order_relaxed);
        const bool uncertain
            = bpm_ack_uncertain.load(std::memory_order_relaxed);
        if(bpm_editor.Saving())
            bpm_editor.CompleteSave(success);
        handled_bpm_ack_revision = acknowledged;
        if(success)
            editor_cue = 2;
        else if(!uncertain)
            editor_cue = 1;
    }

    const int current_song = SelectedSongIndex();
    const bool valid_entry
        = set_valid.load(std::memory_order_acquire) && current_song >= 0
          && static_cast<size_t>(current_song) < backing_set.count;
    BackingBpmEditorInput editor_input = {};
    editor_input.shift_down = shift_down;
    editor_input.stopped
        = stopped
          && !editor_transaction_active.load(std::memory_order_acquire);
    editor_input.valid_entry = valid_entry;
    editor_input.clean_entry_chord = !midi_key_down && !advance_key_down;
    for(size_t selector = 0; selector < 5; ++selector)
        editor_input.selector_down[selector] = selector_down[selector];
    for(size_t key = 0; key < 10; ++key)
        editor_input.white_down[key] = sampled_white[key];

    if(!was_editor_locked)
        active_page.store(static_cast<uint8_t>(page_from_switch),
                          std::memory_order_release);
    if(was_editor_locked
       && (!set_valid.load(std::memory_order_acquire) || !stopped))
        bpm_editor.Initialize(editor_input);
    BackingBpmEditorAction editor_action = {};
    if(bpm_editor.Active() || !was_editor_locked)
    {
        const uint16_t bpm = valid_entry
                                 ? backing_set.songs[current_song].bpm_hundredths
                                 : 0;
        editor_action = bpm_editor.Scan(editor_input, bpm);
    }
    if(editor_action.submit)
    {
        uint32_t revision
            = bpm_request_revision.load(std::memory_order_relaxed) + 1u;
        if(revision == 0)
            ++revision;
        const uint32_t deadline = System::GetNow() + 4700u;
        bpm_request_song.store(static_cast<uint32_t>(current_song),
                               std::memory_order_relaxed);
        bpm_request_generation.store(
            bpm_set_generation.load(std::memory_order_acquire),
            std::memory_order_relaxed);
        bpm_request_value.store(editor_action.requested_hundredths,
                                std::memory_order_relaxed);
        bpm_request_deadline.store(deadline, std::memory_order_relaxed);
        SD_SetOperationDeadline(deadline);
        bpm_request_revision.store(revision, std::memory_order_release);
    }
    else if(editor_action.invalid_value)
        editor_cue = 1;

    if(was_editor_locked && !bpm_editor.Active())
        bpm_editor.Initialize(editor_input);

    const bool editor_locked = bpm_editor.Active();
    const bool had_editor_lock = was_editor_locked || editor_locked;
    const bool ambiguous_shortcut
        = shift_down && any_selector_down
          && (midi_key_down || advance_key_down);
    if(had_editor_lock)
    {
        for(int encoder = 0; encoder < 6; ++encoder)
            hardware.enc[encoder].Increment();
        for(int key = 0; key < kKeyCount; ++key)
            previous_keys[key] = sampled_white[key];
        previous_play = play_down;
        previous_stop = stop_down;
        previous_midi_toggle_key = midi_key_down;
        previous_advance_toggle_key = advance_key_down;
        if(!editor_locked)
            active_page.store(static_cast<uint8_t>(page_from_switch),
                              std::memory_order_release);
        PublishBpmFeedback(editor_cue);
        return;
    }

    static const uint8_t gain_encoder[5] = {3, 0, 1, 2, 5};
    uint32_t levels = 0;
    for(size_t control = 0; control < 5; ++control)
    {
        const int increment = hardware.enc[gain_encoder[control]].Increment();
        if(increment != 0)
        {
            displayed_control.store(static_cast<int>(control),
                                    std::memory_order_relaxed);
            level_changed_at.store(System::GetNow(), std::memory_order_release);
        }
        int value = static_cast<int>(level_steps[control]) + increment;
        if(value < 0)
            value = 0;
        if(value > 32)
            value = 32;
        if(value != level_steps[control])
            MarkSettingsDirty();
        level_steps[control] = static_cast<uint8_t>(value);
        gains[control].SetStep(level_steps[control]);
        levels |= static_cast<uint32_t>(level_steps[control]) << (control * 6u);
    }
    displayed_levels.store(levels, std::memory_order_release);

    if(stopped)
    {
        const int movement = hardware.enc[4].Increment();
        if(movement != 0)
            SetSelectedSong(SelectedSongIndex()
                            + movement);
        for(int key = 0; key < kKeyCount; ++key)
        {
            if(sampled_white[key] && !previous_keys[key])
                SetSelectedSong(
                    static_cast<int>(active_page.load(std::memory_order_relaxed))
                        * kKeyCount
                    + key);
            previous_keys[key] = sampled_white[key];
        }
    }
    else
    {
        for(int key = 0; key < kKeyCount; ++key)
            previous_keys[key] = sampled_white[key];
    }
    SyncMidiEntry();

    const int selected_for_advance = SelectedSongIndex();
    const bool valid_advance_entry
        = set_valid.load(std::memory_order_acquire)
          && selected_for_advance >= 0
          && static_cast<size_t>(selected_for_advance) < backing_set.count;
    if(ambiguous_shortcut)
        previous_advance_toggle_key = advance_key_down;
    else if(BackingMidiToggleOnPress(shift_down, advance_key_down,
                                     valid_advance_entry && stopped
                                         && !editor_transaction_active.load(
                                             std::memory_order_acquire),
                                     previous_advance_toggle_key))
    {
        const BackingAdvance current = static_cast<BackingAdvance>(
            advance_mode_snapshot.load(std::memory_order_acquire));
        const BackingAdvance next = NextBackingAdvance(current);
        advance_mode_snapshot.store(static_cast<uint8_t>(next),
                                    std::memory_order_release);
        PublishAdvanceEdit(selected_for_advance, next);
    }

    if(play_down && !previous_play)
    {
        const BackingTransport::State current = transport.GetState();
        if(current == BackingTransport::State::Stopped)
        {
            if(!AdvanceEditPending()
               && !settings_saving.load(std::memory_order_acquire))
            {
                if(set_valid.load(std::memory_order_acquire))
                {
                    transport.BeginLoad(
                        SelectedSongIndex());
                    storage_error.store(false, std::memory_order_release);
                }
                else
                    reload_set_request.store(true, std::memory_order_release);
            }
        }
        else if(current == BackingTransport::State::Playing)
        {
            transport.Pause();
            if(!midi_output.Pause(SendMidiByte))
                midi_error.store(true, std::memory_order_release);
        }
        else if(current == BackingTransport::State::Paused)
        {
            resume_phase_valid = timing.PositionInBar(
                transport.ConsumedFrames(), resume_phase);
            transport.Play();
            if(!timing.Active())
                transport.ResumeAtBoundary();
        }
        else if(current == BackingTransport::State::PendingResume)
            transport.Play();
    }
    previous_play = play_down;

    if(stop_down && !previous_stop)
    {
        const bool midi_stop_succeeded = midi_output.Stop(SendMidiByte);
        if(!midi_stop_succeeded)
            midi_error.store(true, std::memory_order_release);
        else if((USART1->ISR & USART_ISR_TXE_TXFNF) != 0)
            midi_error.store(false, std::memory_order_release);
        transport.Stop();
        timing.Stop();
        beat_seen.store(false, std::memory_order_release);
        timing_started = false;
        resume_phase_valid = false;
        storage_error.store(false, std::memory_order_release);
        close_file_request.store(true, std::memory_order_release);
    }
    previous_stop = stop_down;

    const int selected = SelectedSongIndex();
    const bool valid_midi_entry
        = set_valid.load(std::memory_order_acquire) && selected >= 0
          && static_cast<size_t>(selected) < backing_set.count;
    if(ambiguous_shortcut)
        previous_midi_toggle_key = midi_key_down;
    else if(BackingMidiToggleOnPress(shift_down, midi_key_down,
                                     valid_midi_entry,
                                     previous_midi_toggle_key))
    {
        const bool enabled = !midi_output.Enabled();
        if(!midi_output.SetEnabled(enabled, timing.Active(), SendMidiByte))
            midi_error.store(true, std::memory_order_release);
        midi_clock_enabled_snapshot.store(enabled, std::memory_order_release);
    }
}

static void AudioCallback(AudioHandle::InputBuffer input,
                          AudioHandle::OutputBuffer output,
                          size_t size)
{
    audio_set_readers.fetch_add(1, std::memory_order_acq_rel);
    ++audio_ticks;
    hardware.ProcessAllControls();
    SyncMidiEntry();
    PollControls();
    SyncMidiEntry();

    for(size_t frame = 0; frame < size; ++frame)
    {
        BackingTransport::State state = transport.GetState();
        if(state == BackingTransport::State::Error && timing_started)
        {
            if(!midi_output.Stop(SendMidiByte))
                midi_error.store(true, std::memory_order_release);
            timing.Stop();
            timing_started = false;
            resume_phase_valid = false;
        }
        if(state == BackingTransport::State::Playing && !timing_started)
        {
            const int index = SelectedSongIndex();
            timing.Start(backing_set.songs[index]);
            beat_seen.store(false, std::memory_order_release);
            timing_started = true;
            resume_phase_valid = false;
        }

        BackingTimingEvent timing_event = {};
        if(timing_started
           && (state == BackingTransport::State::Playing || timing.Active()))
            timing_event = timing.AdvanceFrame();
        if(state == BackingTransport::State::PendingResume
           && timing.Active() && resume_phase_valid
           && timing.CrossedBarPhase(resume_phase))
        {
            transport.ResumeAtBoundary();
            resume_phase_valid = false;
            if(!midi_output.Continue(SendMidiByte))
            {
                midi_output.Stop(SendMidiByte);
                transport.Fail();
                timing.Stop();
                timing_started = false;
                state = BackingTransport::State::Error;
            }
            state = transport.GetState();
        }
        if(!midi_output.Process(
               timing_event, state == BackingTransport::State::Playing,
               SendMidiByte))
        {
            midi_output.Stop(SendMidiByte);
            transport.Fail();
            timing.Stop();
            timing_started = false;
            resume_phase_valid = false;
            state = BackingTransport::State::Error;
        }
        if(timing_event.click)
        {
            metronome_click.Trigger(timing_event.downbeat);
            beat_downbeat.store(timing_event.downbeat, std::memory_order_relaxed);
            beat_at.store(System::GetNow(), std::memory_order_release);
            beat_seen.store(true, std::memory_order_release);
        }

        BackingStereoFrame track = {0.f, 0.f};
        if(state == BackingTransport::State::Playing)
        {
            const bool popped = playback_ring.Pop(track.left, track.right);
            transport.ConsumeFrame(popped);
            if(!popped)
            {
                transport.Fail();
                timing.Stop();
                timing_started = false;
                close_file_request.store(true, std::memory_order_release);
                if(!midi_output.Stop(SendMidiByte))
                    midi_error.store(true, std::memory_order_release);
                state = BackingTransport::State::Error;
            }
            if(popped && transport.ConsumedFrames() >= wave_info.frame_count
               && playback_ring.AvailableToRead() == 0)
            {
                if(!midi_output.Stop(SendMidiByte))
                    midi_error.store(true, std::memory_order_release);
                transport.Complete();
                timing.Stop();
                timing_started = false;
                finish_request.store(true, std::memory_order_release);
            }
        }

        const BackingStereoFrame line = {input[2][frame], input[3][frame]};
        const float click_sample = metronome_click.NextSample();
        const BackingStereoFrame click = {click_sample, click_sample};
        BackingMixGains mix_gains;
        mix_gains.track = gains[0].Next();
        mix_gains.line = gains[1].Next();
        mix_gains.click = gains[2].Next();
        mix_gains.headphones = gains[3].Next();
        mix_gains.main = gains[4].Next();
        const BackingQuadFrame mixed
            = BackingMixFrame(track, line, click, mix_gains);
        output[0][frame] = mixed.headphone_left;
        output[1][frame] = mixed.headphone_right;
        output[2][frame] = mixed.main_left;
        output[3][frame] = mixed.main_right;
        if(mixed.headphone_left == 1.f || mixed.headphone_left == -1.f
           || mixed.headphone_right == 1.f || mixed.headphone_right == -1.f
           || mixed.main_left == 1.f || mixed.main_left == -1.f
           || mixed.main_right == 1.f || mixed.main_right == -1.f)
            clipping.store(true, std::memory_order_relaxed);
    }
    audio_set_readers.fetch_sub(1, std::memory_order_release);
}

static void UpdateLeds()
{
    static uint32_t last_update = 0;
    const uint32_t now = System::GetNow();
    if(now - last_update < 16)
        return;
    last_update = now;

    for(int index = 0; index < 10; ++index)
        SetPthLed(index, 0, 0, 0);
    for(int i = 0; i < 25; ++i)
        SetSmtLed(i, 0, 0, 0);
    const bool blink = ((now / 250u) & 1u) != 0;
    const bool beat_blink = beat_seen.load(std::memory_order_acquire)
                            && BackingMetronomeBlinkVisible(
                                now, beat_at.load(std::memory_order_acquire));
    const bool valid_set = set_valid.load(std::memory_order_acquire);
    const int failed = failed_song.load(std::memory_order_acquire);
    const int current_page = active_page.load(std::memory_order_acquire);
    const int selected = SelectedSongIndex();
    const uint32_t editor_feedback
        = bpm_feedback.load(std::memory_order_acquire);
    const bool editor_active = (editor_feedback & 1u) != 0;
    const bool editor_saving = (editor_feedback & (1u << 1u)) != 0;
    const uint8_t editor_position
        = static_cast<uint8_t>((editor_feedback >> 2u) & 0x7u);
    const uint8_t editor_digit
        = static_cast<uint8_t>((editor_feedback >> 5u) & 0xfu);
    uint8_t editor_cue
        = static_cast<uint8_t>((editor_feedback >> 9u) & 0x3u);
    if(static_cast<int32_t>(
           bpm_feedback_until.load(std::memory_order_acquire) - now)
       <= 0)
        editor_cue = 0;
    for(int key = 0; key < kKeyCount; ++key)
    {
        if(editor_active && failed < 0)
            continue;
        const int index = current_page * kKeyCount + key;
        if(!valid_set || static_cast<size_t>(index) >= backing_set.count)
            continue;
        if(index == selected)
        {
            if(transport.GetState() == BackingTransport::State::Playing
               && beat_blink)
                continue;
            SetSmtLed(kWhiteKeyLeds[key], 0, 160, 255);
        }
        else
            SetSmtLed(kWhiteKeyLeds[key], 0, 80, 0);
    }

    const BackingTransport::State state = transport.GetState();
    const uint32_t levels = displayed_levels.load(std::memory_order_acquire);
    static const uint8_t level_leds[5] = {1, 2, 3, 4, 9};
    for(size_t control = 0; control < 5; ++control)
    {
        const uint8_t step = static_cast<uint8_t>((levels >> (control * 6u)) & 63u);
        const float brightness = BackingLevelBrightness(step);
        SetPthLedFloat(level_leds[control], brightness, brightness, brightness);
    }

    const uint32_t changed_at = level_changed_at.load(std::memory_order_acquire);
    const int control = displayed_control.load(std::memory_order_relaxed);
     if(!editor_active && control >= 0 && control < 5
         && BackingLevelVisible(now, changed_at))
    {
        const uint8_t step = static_cast<uint8_t>((levels >> (control * 6u)) & 63u);
        const uint8_t lit_keys = BackingLevelBar(step);
        uint8_t r = 255, g = 255, b = 255;
        switch(control)
        {
            case 0:
                r = 0; g = 160; b = 255; break;
            case 1:
                r = 255; g = 255; b = 0; break;
            case 2:
                r = 128; g = 0; b = 128; break;
            case 3:
                r = 0; g = 255; b = 0; break;
            default:
                r = 255; g = 255; b = 255; break;
        }
        for(int key = 0; key < kKeyCount; ++key)
        {
            if(key >= lit_keys)
                SetSmtLed(kWhiteKeyLeds[key], 0, 0, 0);
            else
                SetSmtLed(kWhiteKeyLeds[key], r, g, b);
        }
    }

    if(failed < 0 && editor_active)
    {
        if(editor_digit <= 9)
        {
            const int digit_key = BackingBpmWhiteKeyIndex(editor_digit);
            SetSmtLed(kWhiteKeyLeds[digit_key], 255, 255, 255);
        }
        if(editor_position < 5)
        {
            uint8_t red = 255;
            uint8_t green = 255;
            uint8_t blue = 255;
            if(editor_cue == 1)
            {
                green = 0;
                blue = 0;
            }
            else if(editor_saving)
            {
                green = 128;
                blue = 0;
            }
            SetSmtLed(kBpmSelectorLeds[editor_position], red, green, blue);
        }
    }
    else if(failed < 0 && editor_cue == 2 && editor_position < 5)
        SetSmtLed(kBpmSelectorLeds[editor_position], 0, 255, 0);
    else if(failed < 0 && editor_cue == 1 && editor_position < 5)
        SetSmtLed(kBpmSelectorLeds[editor_position], 255, 0, 0);

    SetPthLedFloat(kEncoder1Led, 0.f, 160.f / 255.f, 1.f);
    SetPthLedFloat(kEncoder2Led, 1.f, 1.f, 0.f);
    SetPthLedFloat(kEncoder3Led, .5f, 0.f, .5f);
    SetPthLedFloat(kEncoder4Led, 0.f, 1.f, 0.f);

    if(beat_seen.load(std::memory_order_acquire)
       && (state == BackingTransport::State::Playing
           || state == BackingTransport::State::Paused
           || state == BackingTransport::State::PendingResume)
       && BackingBeatVisible(now, beat_at.load(std::memory_order_acquire)))
    {
        if(beat_downbeat.load(std::memory_order_relaxed))
            SetPthLedFloat(5, 0.f, 1.f, 1.f);
        else
            SetPthLedFloat(6, 0.f, 1.f, 1.f);
    }
    if(BackingPlayLight(state, now))
        SetPthLedFloat(7, 0.f, 1.f, 0.f);
    if(BackingStopLight(state))
        SetPthLedFloat(kLoopLed, 1.f, 0.f, 0.f);

    if(failed >= 0)
    {
        for(int key = 0; key < kKeyCount; ++key)
        {
            const int index = current_page * kKeyCount + key;
            if(index == failed)
                SetSmtLed(kWhiteKeyLeds[key], blink ? 255 : 0, 0, 0);
            else if(!valid_set)
                SetSmtLed(kWhiteKeyLeds[key], 0, 0, 0);
        }
    }

    if(!editor_active && valid_set && selected >= 0
       && static_cast<size_t>(selected) < backing_set.count)
    {
        if(midi_clock_enabled_snapshot.load(std::memory_order_acquire))
            SetSmtLed(kMidiClockLed, 0, 255, 0);
        else
            SetSmtLed(kMidiClockLed, 255, 0, 0);

        switch(static_cast<BackingAdvance>(
            advance_mode_snapshot.load(std::memory_order_acquire)))
        {
            case BackingAdvance::Wait:
                SetSmtLed(kAdvanceModeLed, 255, 0, 0);
                break;
            case BackingAdvance::Auto:
                SetSmtLed(kAdvanceModeLed, 0, 0, 255);
                break;
            case BackingAdvance::Loop:
                SetSmtLed(kAdvanceModeLed, 255, 255, 0);
                break;
        }
    }

    const bool clipped = clipping.exchange(false, std::memory_order_acq_rel);
    if(storage_error.load(std::memory_order_acquire)
       || midi_error.load(std::memory_order_acquire)
       || !set_valid.load(std::memory_order_acquire)
       || transport.Underrun())
        SetPthLedFloat(0, 1.f, 0.f, 0.f);
    else if(clipped || settings_dirty.load(std::memory_order_acquire)
            || settings_error.load(std::memory_order_acquire)
            || settings_missing.load(std::memory_order_acquire))
        SetPthLedFloat(0, 1.f, .5f, 0.f);
    else if(state == BackingTransport::State::Playing)
        SetPthLedFloat(0, 0.f, 1.f, 0.f);
    else if(state == BackingTransport::State::Paused
            || state == BackingTransport::State::PendingResume)
        SetPthLedFloat(0, 1.f, .5f, 0.f);
    else
        SetPthLedFloat(0, 0.f, 0.f, .2f);
    fill_led_data();
}

static void MainLoop()
{
    static uint32_t previous_audio_ticks = 0;
    if(audio_ticks != previous_audio_ticks)
    {
        previous_audio_ticks = audio_ticks;
        IWDG1->KR = 0x0000AAAA;
    }
    ServiceCardPresence();
    ServiceEditorProtocol();
    ServiceSetReload();
    ServiceAdvanceEdit();
    ServicePlayback();
    ServiceSettings();
    ServiceBpmEdit();
    UpdateLeds();
    LedChainWatchdog();
    System::DelayUs(10);
}

int main(void)
{
    hardware.Init();
    MidiUartHandler::Config midi_config;
    midi_uart.Init(midi_config);

    MidiUsbHandler::Config usb_midi_config;
    usb_midi_config.transport_config.periph = MidiUsbTransport::Config::EXTERNAL;
    usb_midi_config.transport_config.tx_retry_count = 0;
    usb_midi.Init(usb_midi_config);
    usb_midi.Listen();

    hardware.MpWrite(0x0c, 0B01010001);
    hardware.MpReadAll();
    for(size_t i = 0; i < 10; ++i)
    {
        hardware.LowBatteryLockoutCheck();
        System::Delay(10);
    }

    SdmmcHandler::Config sd_config;
    sd_config.speed = SdmmcHandler::Speed::FAST;
    sd_config.width = SdmmcHandler::BusWidth::BITS_4;
    sdmmc.Init(sd_config);
    fatfs.Init(FatFSInterface::Config::MEDIA_SD);
    f_mount(&fatfs.GetSDFileSystem(), fatfs.GetSDPath(), 1);
    if(disk_status(0) == RES_OK)
        f_mkdir("BACKING-TRACKS");
    set_valid.store(LoadSetFromCard() && PreflightSet(),
                    std::memory_order_release);
    bpm_set_generation.fetch_add(1, std::memory_order_acq_rel);
    card_present.store(disk_status(0) == RES_OK, std::memory_order_release);
    if(disk_status(0) == RES_OK)
        LoadSettings();
    if(set_valid.load(std::memory_order_acquire))
        PublishSelectedSong(0, true);
    else
        storage_error.store(true, std::memory_order_release);

    playback_ring.Init(playback_samples, kPlaybackRingFrames);
    for(size_t i = 0; i < 5; ++i)
        gains[i].Init(level_steps[i]);

    LedSetup();
    uint32_t sleep_state = 0;
    for(int i = 0; i < 5000; ++i)
    {
        hardware.ProcessAllControls();
        sleep_state += hardware.button_sr.State(
                           static_cast<int>(Hardware::SwId::KEY_26))
                       && hardware.button_sr.State(
                           static_cast<int>(Hardware::SwId::KEY_27))
                       && hardware.button_sr.State(
                           static_cast<int>(Hardware::SwId::KEY_28));
        System::DelayUs(100);
    }
    if(sleep_state > 4000)
        hardware.MpWrite(0x08, 0B10111111);

    for(int key = 0; key < kKeyCount; ++key)
        previous_keys[key] = hardware.button_sr.State(kWhiteKeys[key]);
    previous_midi_toggle_key
        = hardware.button_sr.State(kMidiClockToggleKey);
    previous_advance_toggle_key
        = hardware.button_sr.State(kAdvanceToggleKey);
    previous_play = hardware.button_sr.State(
        static_cast<int>(Hardware::SwId::KEY_27));
    previous_stop = hardware.button_sr.State(
        static_cast<int>(Hardware::SwId::KEY_28));
    BackingBpmEditorInput initial_editor_input = {};
    initial_editor_input.shift_down
        = hardware.button_sr.State(kMidiClockModifierKey);
    initial_editor_input.stopped
        = transport.GetState() == BackingTransport::State::Stopped;
    const int initial_selected_song = SelectedSongIndex();
    initial_editor_input.valid_entry
        = set_valid.load(std::memory_order_acquire)
          && initial_selected_song >= 0
          && static_cast<size_t>(initial_selected_song) < backing_set.count;
    initial_editor_input.clean_entry_chord
        = !hardware.button_sr.State(kMidiClockToggleKey)
          && !hardware.button_sr.State(kAdvanceToggleKey);
    for(size_t selector = 0; selector < 5; ++selector)
        initial_editor_input.selector_down[selector]
            = hardware.button_sr.State(kBpmSelectorKeys[selector]);
    for(size_t key = 0; key < 10; ++key)
        initial_editor_input.white_down[key]
            = hardware.button_sr.State(kWhiteKeys[key]);
    bpm_editor.Initialize(initial_editor_input);

    hardware.StartAudio(AudioCallback);
    IWDG1->KR = 0x0000CCCC;
    IWDG1->KR = 0x00005555;
    IWDG1->PR = 4;
    IWDG1->RLR = 1000;
    while(IWDG1->SR != 0) {}
    IWDG1->KR = 0x0000AAAA;

    hardware.usb_sw.Write(false);
    System::Delay(1);
    hardware.MpWrite(0x0a, 0B00100100);
    System::Delay(1);
    hardware.usb_sw.Write(true);

    while(1)
        MainLoop();
}