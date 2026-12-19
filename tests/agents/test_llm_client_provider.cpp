// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#include <httplib.h>

#include <catch2/catch_test_macros.hpp>
#include <cstdlib>
#include <optional>
#include <string>
#include <thread>

#include "magda/daw/core/LLMClientProvider.hpp"

using magda::Config;

namespace {

class ScopedCredentialEnvironment {
  public:
    explicit ScopedCredentialEnvironment(const char* name) : name_(name) {
        if (const auto* old = std::getenv(name_))
            previous_ = old;
    }
    ~ScopedCredentialEnvironment() {
        set(previous_ ? previous_->c_str() : nullptr);
    }
    ScopedCredentialEnvironment(const ScopedCredentialEnvironment&) = delete;
    ScopedCredentialEnvironment& operator=(const ScopedCredentialEnvironment&) = delete;

    void set(const char* value) {
#if JUCE_WINDOWS
        _putenv_s(name_, value != nullptr ? value : "");
#else
        if (value != nullptr)
            setenv(name_, value, 1);
        else
            unsetenv(name_);
#endif
    }

  private:
    const char* name_;
    std::optional<std::string> previous_;
};

Config::AgentLLMConfig anthropic(const std::string& model) {
    Config::AgentLLMConfig config;
    config.provider = magda::provider::ANTHROPIC;
    config.model = model;
    config.apiKey = "test";
    return config;
}

TEST_CASE("Provider credentials follow the service even when the request format is shared",
          "[agents][llm-provider]") {
    using namespace magda::provider;
    ScopedCredentialEnvironment openai("OPENAI_API_KEY");
    ScopedCredentialEnvironment deepseek("DEEPSEEK_API_KEY");
    ScopedCredentialEnvironment openrouter("OPENROUTER_API_KEY");
    ScopedCredentialEnvironment anthropicKey("ANTHROPIC_API_KEY");
    ScopedCredentialEnvironment gemini("GEMINI_API_KEY");
    openai.set("fixture-openai");
    deepseek.set(nullptr);
    openrouter.set(nullptr);
    anthropicKey.set("fixture-anthropic");
    gemini.set("fixture-gemini");

    const auto configured = [](const char* providerName, const char* key = "") {
        Config::AgentLLMConfig config;
        config.provider = providerName;
        config.apiKey = key;
        return magda::toLLMProviderConfig(config, "tool-loop");
    };
    CHECK(configured(DEEPSEEK).apiKey.isEmpty());
    CHECK(configured(OPENROUTER).apiKey.isEmpty());
    CHECK(configured("unknown-provider").apiKey.isEmpty());

    deepseek.set("fixture-deepseek");
    openrouter.set("fixture-openrouter");
    CHECK(configured(DEEPSEEK).apiKey == "fixture-deepseek");
    CHECK(configured(OPENROUTER).apiKey == "fixture-openrouter");
    CHECK(configured(OPENROUTER, "fixture-explicit").apiKey == "fixture-explicit");
    CHECK(configured(OPENAI_CHAT).apiKey == "fixture-openai");
    CHECK(configured(OPENAI_RESPONSES).apiKey == "fixture-openai");
    CHECK(configured(ANTHROPIC).apiKey == "fixture-anthropic");
    CHECK(configured(GEMINI).apiKey == "fixture-gemini");
}

}  // namespace

TEST_CASE("Provider clients send and decode their HTTP formats on a loopback endpoint",
          "[agents][llm-provider]") {
    using namespace magda::provider;
    constexpr auto chat = R"({"choices":[{"message":{"content":"fixture reply"}}]})";
    struct ProviderFixture {
        const char* providerName;
        const char* path;
        const char* authHeader;
        const char* authValue;
        const char* reply;
    };
    constexpr ProviderFixture cases[] = {
        {OPENAI_CHAT, "/chat/completions", "Authorization", "Bearer fixture-key", chat},
        {OPENAI_RESPONSES, "/responses", "Authorization", "Bearer fixture-key",
         R"({"output":[{"type":"message","content":[{"type":"output_text","text":"fixture reply"}]}]})"},
        {ANTHROPIC, "/messages", "x-api-key", "fixture-key",
         R"({"content":[{"type":"text","text":"fixture reply"}]})"},
        {GEMINI, "/v1beta/models/fixture-model:generateContent", "x-goog-api-key", "fixture-key",
         R"({"candidates":[{"content":{"parts":[{"text":"fixture reply"}]}}]})"},
        {DEEPSEEK, "/chat/completions", "Authorization", "Bearer fixture-key", chat},
        {OPENROUTER, "/chat/completions", "Authorization", "Bearer fixture-key", chat},
        {LOCAL_SERVER, "/v1/chat/completions", "Authorization", "Bearer fixture-key", chat},
    };

    for (const auto& fixture : cases) {
        DYNAMIC_SECTION(fixture.providerName) {
            httplib::Server server;
            server.new_task_queue = [] { return new httplib::ThreadPool(1); };
            server.Post(fixture.path, [&](const httplib::Request& request,
                                          httplib::Response& reply) {
                if (request.get_header_value(fixture.authHeader) != fixture.authValue) {
                    reply.status = 401;
                    reply.set_content("Unexpected authentication header", "text/plain");
                    return;
                }
                if (!juce::JSON::parse(juce::String::fromUTF8(request.body.c_str())).isObject() ||
                    request.body.find("fixture prompt") == std::string::npos) {
                    reply.status = 400;
                    reply.set_content("Expected a JSON request containing the prompt",
                                      "text/plain");
                    return;
                }
                reply.set_content(fixture.reply, "application/json");
            });
            const auto port = server.bind_to_any_port("127.0.0.1");
            REQUIRE(port > 0);
            const std::jthread listener([&] { server.listen_after_bind(); });
            const juce::ScopeGuard stopListening{[&] { server.stop(); }};
            server.wait_until_ready();
            REQUIRE(server.is_running());

            Config::AgentLLMConfig config;
            config.provider = fixture.providerName;
            config.model = "fixture-model";
            config.apiKey = "fixture-key";
            config.baseUrl = "http://127.0.0.1:" + std::to_string(port);
            const auto client = magda::createLLMClient(config, "provider-test");
            REQUIRE(client != nullptr);

            llm::Request request;
            request.userMessage = "fixture prompt";
            const auto response = client->sendRequest(request);
            INFO(response.error);
            REQUIRE(response.success);
            CHECK(response.text == "fixture reply");
        }
    }
}

TEST_CASE("The tool loop asks a model that always thinks for its thinking summary",
          "[agents][llm-provider]") {
    CHECK(magda::toLLMProviderConfig(anthropic("claude-fable-5"), "tool-loop").thinkingDisplay ==
          "summarized");
    CHECK(magda::toLLMProviderConfig(anthropic("claude-opus-5-5"), "tool-loop").thinkingDisplay ==
          "summarized");
    CHECK(magda::toLLMProviderConfig(anthropic("claude-opus-4-8"), "tool-loop")
              .thinkingDisplay.isEmpty());
    CHECK(
        magda::toLLMProviderConfig(anthropic("claude-fable-5"), "chord").thinkingDisplay.isEmpty());
}
