from relay.config import Settings
from relay.providers import contract_report


def test_llm_contract_reports_configured_model():
    settings = Settings(
        **{
            "LLM_PROVIDER": "dashscope-openai-compatible",
            "LLM_MODEL": "qwen3.8-flash",
            "DASHSCOPE_API_KEY": "test-key",
        }
    )
    llm = next(item for item in contract_report(settings) if item["kind"] == "llm")
    assert llm["model"] == "qwen3.8-flash"
