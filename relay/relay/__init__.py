"""Reading Companion Voice Relay.

ESP32 device -> WSS /api/v1/voice/stream -> streaming ASR -> streaming LLM.

Package layout follows the relay design in relay/README.md:
    relay/
      main.py protocol.py session.py auth.py metrics.py
      providers/{asr_*, llm_*}.py
      tests/
"""

__version__ = "0.1.0"
SERVICE_NAME = "voice-relay"
