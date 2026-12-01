# Local re-transcription (the "local" tier)

`transcribe_gadget_voice.py` re-transcribes a gadget voice note on the
Muse VM itself, with [faster-whisper](https://github.com/SYSTRAN/faster-whisper)
running locally. It is one of the four transcription tiers described in
[docs/voice-transcription.md](../../docs/voice-transcription.md); this
one needs **no firmware change and no external service**.

## Why

A voice turn reaches the VM as two things: a WAV file of the recording
and a transcript produced by the platform. The platform transcript is
the weak link for far-field, short, non-English speech — it can mishear
words or even return the sentence in the wrong language, and the
session then answers something the user never said.

The local tier fixes that on the receiving side: re-transcribe the
delivered WAV with a real speech model on the VM, and treat the local
transcript as authoritative. The recording itself is fine — only the
platform's transcription of it is replaced.

## How it works

1. The gadget sends a voice turn (default tier: platform voice note).
2. The platform delivers the WAV to the VM as part of the turn.
3. Something on the VM runs this script on that WAV — for example the
   session tooling that handles the gadget's voice turns — and uses
   its output as the user's message.

The script prints two lines: `lang=<code> p=<probability>` and the
transcript. It first runs a fast primary model (default `small`,
roughly 13 s for a few seconds of audio on a modest VM, model load
included). If the language confidence comes back below `--threshold`
(default 0.5), it retries with a larger fallback model (default
`large-v3-turbo`, roughly a minute) and keeps whichever result is more
confident.

One implementation detail matters: the delivered WAV's header is
*unfinalized* — the data chunk declares `0xFFFFFFFF` bytes and the
frame count is a placeholder, which crashes strict WAV readers. The
script parses the data chunk manually and trusts the bytes actually
present, so no separate repair step is needed. Well-formed WAV files
work too.

## Setup

```sh
pip install -r requirements.txt
```

The first run downloads the chosen Whisper models into the local
faster-whisper cache.

## Usage

```sh
python3 transcribe_gadget_voice.py /path/to/voice_note.wav
python3 transcribe_gadget_voice.py note.wav --model small --language zh
MUSE_ASR_MODEL=tiny python3 transcribe_gadget_voice.py note.wav
```

| Option | Default | Meaning |
|---|---|---|
| `--model` | `small` (env `MUSE_ASR_MODEL`) | primary model: fast, runs on every note |
| `--fallback-model` | `large-v3-turbo` (env `MUSE_ASR_FALLBACK_MODEL`) | retry model for low-confidence results; empty string disables |
| `--language` | auto-detect | force an ISO language code |
| `--threshold` | `0.5` | language probability below which the fallback runs |

## Scope

- Turn-based voice only: push-to-talk notes and voice messages. It
  does not apply to the live-call path, which streams audio and needs
  streaming recognition.
- The audio must be 16 kHz mono PCM16 WAV, which is what the gadget
  records and the platform delivers.
- CPU-only by design (int8). On a small shared VM the primary model is
  the difference between "a few seconds" and "a minute" — keep it
  small and let the fallback handle the rare hard note.
