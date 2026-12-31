#include "machine/audio_path.h"

#include <numeric>

namespace vitaemu {

namespace {
constexpr Addr kNothing = 0x1D000000;  // reads as zero, takes anything
constexpr Addr kI2s0 = 0xE0420000, kPort = 0x10000, kI2sData = 0x100, kCodecPort = 7, kMixer0 = 0xE04A0000,
               kDigital = 0xE04D8000;
constexpr Addr kSpeakers = kI2s0 + kCodecPort * kPort + kI2sData;
constexpr std::uint32_t kMasterClock = 512;  // of the clocks' source for one sample at 48,000 a second
constexpr std::uint32_t kFastest = 4;  // times the output's rate: the most that the driver's program can bring down
constexpr std::uint32_t kFinest = 100'000;  // PlayStation games take 81,664 frames for 88,717 of the output
constexpr std::uint64_t kBehind = kSoundRate / 10;

bool is_i2s(Addr at) { return at >= kI2s0 && at < kMixer0 && at % kPort == kI2sData && (at - kI2s0) / kPort != 6; }
bool is_mixer(Addr at) { return at >= kMixer0 && at < kMixer0 + 3 * kPort; }
unsigned mixer_of(Addr at) { return static_cast<unsigned>((at - kMixer0) / kPort); }
std::optional<unsigned> input_of(Addr at) {
    for (unsigned n = 0; n < 2; n++) {
        if (is_mixer(at) && at % kPort == AudioMixer::kInput[n])
            return n;
    }
    return std::nullopt;
}
bool is_output(Addr at) { return is_mixer(at) && at % kPort == AudioMixer::kOutput; }

Bytes bytes_of(const std::vector<SoundFrame>& frames) {
    Bytes out;
    for (const SoundFrame& frame : frames) {
        for (const std::int16_t side : frame) {
            out.push_back(static_cast<std::uint8_t>(side));
            out.push_back(static_cast<std::uint8_t>(side >> 8));
        }
    }
    return out;
}
}  // namespace

AudioPath::AudioPath(Diagnostics& diag, std::shared_ptr<AudioCodec> codec, std::shared_ptr<RegisterList> clocks,
                     std::shared_ptr<RegisterList> speaker_port, const Bytes& program)
    : mixers{std::make_shared<AudioMixer>(0, diag, program), std::make_shared<AudioMixer>(1, diag, program),
             std::make_shared<AudioMixer>(2, diag, program)},
      diag_(diag),
      codec_(std::move(codec)),
      clocks_(std::move(clocks)),
      speaker_port_(std::move(speaker_port)) {}

AudioPath::~AudioPath() = default;

void AudioPath::run_programs(bool run) {
    finish();
    programs_ = run;
    for (const auto& mixer : mixers)
        mixer->run_program(run);
}

// The rate of a transfer is that of the mixer's input it goes to; all else has 48,000 a second.
std::optional<SoundRate> AudioPath::rate(std::optional<Addr> from, std::optional<Addr> to) {
    if (from && *from != kNothing && !is_i2s(*from) && !is_output(*from))
        return std::nullopt;
    if (!to || *to == kNothing || *to == kSpeakers || *to == kDigital)
        return SoundRate{};
    const std::optional<unsigned> input = input_of(*to);
    return input ? clock(mixer_of(*to), *input) : std::nullopt;
}

// Two dividers take turns: so many periods of the one, then so many of the other.
std::optional<SoundRate> AudioPath::clock(unsigned mixer, unsigned input) const {
    const Addr divider = 0x08 + 0x18 * mixer + 8 * input;
    const std::uint32_t one = clocks_->peek(divider);
    const std::uint32_t other = clocks_->peek(divider + 4);
    const std::uint32_t periods = (one >> 16) + (other >> 16);
    const std::uint32_t ticks = (one >> 16) * (one & 0xFFFF) + (other >> 16) * (other & 0xFFFF);
    if (!(clocks_->peek(0) >> (3 * mixer + input) & 1) || !periods || !ticks)
        return std::nullopt;
    const std::uint32_t frames = periods * kMasterClock;
    const std::uint32_t common = std::gcd(frames, ticks);
    if (frames / common > (programs_ ? kFastest : 1) * (ticks / common) || ticks / common > kFinest)
        return std::nullopt;  // too fast, or a fraction that no rate of the driver's has
    return SoundRate{frames / common, ticks / common};
}

// Who gives comes before who takes: memory and I2S, then one mixer after the other.
unsigned AudioPath::order(std::optional<Addr> from) const { return from && is_mixer(*from) ? 1 + mixer_of(*from) : 0; }

// The model does it at once.
void AudioPath::later(unsigned mixer, std::function<void()> job) {
    if (programs_) {
        lanes_[mixer].post(std::move(job));
    } else {
        job();
    }
}

AudioPath::Piece AudioPath::mix(Addr from, std::uint64_t at, std::size_t count) {
    const unsigned n = mixer_of(from);
    const auto promise = std::make_shared<std::promise<Mixed>>();
    later(n, [mixer = mixers[n].get(), promise, at, count, clocks = AudioMixer::Clocks{clock(n, 0), clock(n, 1)}] {
        std::vector<SoundFrame> frames = mixer->take(at, count, clocks);
        promise->set_value({std::move(frames), mixer->trouble()});
    });
    return promise->get_future().share();
}

void AudioPath::tell(const Played& played) {
    const Mixed& mixed = played.piece.get();
    if (!mixed.trouble.empty())
        diag_.stop("unknown audio mixer operation", mixed.trouble);
    if (played.to == kDigital && on_digital_sound)
        on_digital_sound(sound_time(played.at), bytes_of(mixed.frames));
    if (played.to == kSpeakers && on_sound)
        on_sound(sound_time(played.at), bytes_of(codec_->play(mixed.frames)));
}

void AudioPath::hand_out(std::uint64_t until) {
    while (!played_.empty() && (!programs_ || played_.front().end + kBehind <= until)) {
        const Played played = std::move(played_.front());
        played_.pop_front();
        tell(played);
    }
}

void AudioPath::finish() {
    hand_out(UINT64_MAX);
    for (Lane& lane : lanes_)
        lane.finish();
}

std::vector<SoundFrame> AudioPath::take(Addr from, std::uint64_t at, std::size_t count) {
    if (is_output(from)) {
        const Played now{kNothing, at, at + count, mix(from, at, count)};
        tell(now);
        return now.piece.get().frames;
    }
    return on_record && is_i2s(from) ? on_record(from, at, count) : std::vector<SoundFrame>(count);
}

void AudioPath::give(Addr to, std::uint64_t at, SoundRate rate, bool goes_on, std::vector<SoundFrame> frames) {
    std::promise<Mixed> promise;
    const std::size_t count = frames.size();
    promise.set_value({std::move(frames), {}});
    send(to, at, rate, goes_on, promise.get_future().share(), count);
}

void AudioPath::pass(Addr from, Addr to, std::uint64_t at, SoundRate rate, bool goes_on, std::size_t count) {
    if (is_output(from)) {
        send(to, at, rate, goes_on, mix(from, at, count), count);
    } else {
        give(to, at, rate, goes_on, take(from, at, count));
    }
}

void AudioPath::send(Addr to, std::uint64_t at, SoundRate rate, bool goes_on, const Piece& piece, std::size_t count) {
    if (const std::optional<unsigned> input = input_of(to)) {
        later(mixer_of(to), [mixer = mixers[mixer_of(to)].get(), input = *input, at, rate, goes_on, piece] {
            mixer->put(input, at, rate, goes_on, piece.get().frames);
        });
    }
    // Bit 0 of 0x04 and of 0x24 is set for a port that is on.
    const bool heard = to == kSpeakers ? (speaker_port_->peek(0x04) & speaker_port_->peek(0x24) & 1) != 0
                                       : to != kDigital || !digital_is_heard || digital_is_heard();
    played_.push_back({heard ? to : kNothing, at, at + count, piece});
    hand_out(at + count);
}

}  // namespace vitaemu
