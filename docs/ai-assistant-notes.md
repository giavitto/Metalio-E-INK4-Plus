# AI Assistant, Digest & Homelab Voice Notes (Future Plan)

Parked ideas for when the homelab always-on assistant is ready.

## Chosen Split

1. **In-Reader `Ask` (KOAssistant-style)** — integrated directly into the Reader selection overlay (`Highlight | Strikeout | Define | Ask | Note | Cancel`).
   - Prompt actions: *Explain*, *Summarize*, *Translate*, *Define*, *Custom*.
   - **Paged** monochrome output cards (avoid scrolling to minimize e-ink ghosting).
   - One-tap **Save to Notes** into `metalio/e-ink/notes/<slug>/index.jsonl`.
   - Auth/billing: BYOK via `metalio/e-ink/settings/assistant.json` (Gemini AI Studio free tier — can reuse `tts.json` key — Anthropic API key, OpenRouter, or local Ollama on LAN).
   - Reference: `zeeyado/koassistant.koplugin` (also supports OpenAI ChatGPT Plus/Pro device-code OAuth; Claude Pro/Max consumer OAuth is not natively supported outside official Claude apps/CLI).

2. **Standalone `Digest` App** — separate screen (or tab) showing a calm morning briefing generated from:
   - `metalio/e-ink/rss/feeds.txt` articles
   - Recent book highlights & voice notes
   - Optional scheduled script pushing clean Markdown/EPUB directly to SD (overnight AI newspaper pattern, e.g. TRMNL/Calibre workflows).

3. **Homelab Always-On Voice Assistant (Paired Client)**
   - Pair the Metalio (16 kHz BH1098G mic + speaker) to an always-on assistant running in the homelab (e.g. self-hosted `xiaozhi-esp32-server` pattern, or custom FastAPI/Whisper/LLM/TTS endpoint over LAN or plain WireGuard).
   - Keep keys, repo access, and heavy STT/LLM inference on the homelab box.
   - Metalio's stock `xiaozhi.me` cloud endpoints remain stripped for privacy.

## Explicitly Deferred / Skipped

- **Glanceable status/approval desk monitor** (`EleksCava-InkPet` / `clawdometer-eink` style): skipped — not needed.
- **Direct Tailscale / eduVPN on ESP32-S31**: not practical (Tailscale Go client too large for 5 MB `ota_0`; eduVPN requires browser SSO/OAuth2 cert rotation). Plain static WireGuard (`esp_wireguard`) is possible if ever needed for home LAN reachability.
- **Private Claude Code Remote Control API (`/v1/code/sessions/*`)**: no official public third-party REST API; keep using official Claude iOS/web app for work firewall-穿透 Remote Control, or use a jump box / SSH over eduVPN/Tailscale later.
