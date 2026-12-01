# Example: self-hosted transcription server

`stt_server.py` is the minimal reference implementation for the
firmware's **own-server** transcription tier: an OpenAI-compatible
`POST /v1/audio/transcriptions` endpoint backed by
[faster-whisper](https://github.com/SYSTRAN/faster-whisper) on the
host. The firmware speaks exactly the same request/response shape to
this server as to a hosted API (OpenAI, Groq, …), so the two are
interchangeable from the gadget's point of view.

See [docs/voice-transcription.md](../../docs/voice-transcription.md)
for the four transcription tiers and how to choose between them.

## Run it

```sh
pip install -r requirements.txt
python3 stt_server.py --host 192.168.1.10 --port 8771 --model small
```

- `--host`: bind an interface the gadget can reach — its LAN address,
  not `127.0.0.1` (that is only reachable from the server itself).
- `--model`: any faster-whisper model. `small` is the measured
  sweet spot for a small CPU (see the latency notes in the tiers doc);
  the model loads once at startup and stays resident, so requests pay
  inference only.

The first run downloads the model into the local faster-whisper cache.

## Point the firmware at it

In your board's sdkconfig fragment (or via `idf.py menuconfig`):

```
CONFIG_MUSE_STT_API=y
CONFIG_MUSE_STT_API_URL="http://192.168.1.10:8771/v1/audio/transcriptions"
CONFIG_MUSE_STT_API_MODEL="small"
CONFIG_MUSE_STT_API_LANGUAGE="zh"
```

No API key is needed against this server (`CONFIG_MUSE_STT_API_KEY`
stays empty). If a request fails — server down, bad response, empty
transcript — the firmware falls back to the platform voice note for
that turn and logs why, so a stopped server never silences the gadget.

## Limits

This is a starting point, not a production service: no auth, no TLS,
no request queueing (requests are handled on threads as they arrive).
Run it on a network you trust, or put a real reverse proxy in front
before exposing it further.
