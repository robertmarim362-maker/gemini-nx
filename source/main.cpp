#include <switch.h>
#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include <string>
#include <vector>
#include <fstream>
#include <filesystem>
#include <thread>
#include <mutex>
#include <atomic>
#include <algorithm>
#include <cstring>

using json = nlohmann::json;
namespace fs = std::filesystem;

static const std::string CONFIG_DIR  = "sdmc:/switch/gemini-nx";
static const std::string CONFIG_PATH = "sdmc:/switch/gemini-nx/config.json";

struct AppConfig {
    std::string apiKey = "COLE_SUA_API_KEY_AQUI";
    std::string model  = "gemini-2.5-flash";
    std::string systemPrompt =
        "Voce e o Gemini rodando nativamente em um Nintendo Switch. "
        "Responda em portugues de forma direta, util e sem markdown complexo "
        "(nao use tabelas nem asteriscos excessivos), pois o texto sera lido em uma tela 720p.";
};

struct ChatMessage {
    bool isUser;
    std::string text;
};

struct AppState {
    AppConfig config;
    std::vector<ChatMessage> messages;
    json conversationHistory = json::array();
    std::mutex mtx;
    std::atomic<bool> isRequesting{false};
    std::string statusText = "Pronto";
    int scrollY = 0;
    int maxScrollY = 0;
    bool autoScrollBottom = true;
};

static size_t CurlWriteCallback(void* contents, size_t size, size_t nmemb, void* userp) {
    size_t totalSize = size * nmemb;
    static_cast<std::string*>(userp)->append(static_cast<char*>(contents), totalSize);
    return totalSize;
}

static std::string CleanTextForScreen(const std::string& input) {
    std::string out;
    out.reserve(input.size());
    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '*' && i + 1 < input.size() && input[i + 1] == '*') {
            i++;
            continue;
        }
        if (input[i] == '') continue;
        out.push_back(input[i]);
    }
    return out;
}

static void SaveDefaultConfig(const AppConfig& cfg) {
    std::error_code ec;
    fs::create_directories(CONFIG_DIR, ec);
    json j;
    j["api_key"] = cfg.apiKey;
    j["model"] = cfg.model;
    j["system_prompt"] = cfg.systemPrompt;

    std::ofstream file(CONFIG_PATH);
    if (file.is_open()) {
        file << j.dump(4);
    }
}

static bool LoadConfig(AppConfig& cfg) {
    if (!fs::exists(CONFIG_PATH)) {
        SaveDefaultConfig(cfg);
        return false;
    }

    std::ifstream file(CONFIG_PATH);
    if (!file.is_open()) return false;

    json j = json::parse(file, nullptr, false);
    if (j.is_discarded()) return false;

    if (j.contains("api_key") && j["api_key"].is_string()) {
        cfg.apiKey = j["api_key"].get<std::string>();
    }
    if (j.contains("model") && j["model"].is_string()) {
        cfg.model = j["model"].get<std::string>();
    }
    if (j.contains("system_prompt") && j["system_prompt"].is_string()) {
        cfg.systemPrompt = j["system_prompt"].get<std::string>();
    }

    return !cfg.apiKey.empty() && cfg.apiKey != "COLE_SUA_API_KEY_AQUI";
}

static void SendPromptWorker(AppState* state, std::string userPrompt) {
    std::string apiKey;
    std::string model;
    std::string sysPrompt;
    json payload;

    {
        std::lock_guard<std::mutex> lock(state->mtx);
        apiKey = state->config.apiKey;
        model = state->config.model;
        sysPrompt = state->config.systemPrompt;

        state->messages.push_back({true, userPrompt});
        state->conversationHistory.push_back({
            {"role", "user"},
            {"parts", json::array({ {{"text", userPrompt}} })}
        });

        payload["systemInstruction"] = {
            {"parts", json::array({ {{"text", sysPrompt}} })}
        };
        payload["contents"] = state->conversationHistory;
        state->statusText = "Gemini pensando...";
        state->autoScrollBottom = true;
    }

    std::string url = "https://generativelanguage.googleapis.com/v1beta/models/" +
                      model + ":generateContent?key=" + apiKey;
    std::string jsonBody = payload.dump();
    std::string responseString;

    CURL* curl = curl_easy_init();
    CURLcode res = CURLE_FAILED_INIT;
    long httpCode = 0;

    if (curl) {
        struct curl_slist* headers = nullptr;
        headers = curl_slist_append(headers, "Content-Type: application/json");

        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, jsonBody.c_str());
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, CurlWriteCallback);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &responseString);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);

        res = curl_easy_perform(curl);
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);

        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);
    }

    std::string replyText;
    bool success = false;

    if (res != CURLE_OK) {
        replyText = std::string("[Erro de Rede] ") + curl_easy_strerror(res) +
                    "
Verifique se o Wi-Fi esta conectado.";
    } else {
        json respJson = json::parse(responseString, nullptr, false);
        if (respJson.is_discarded()) {
            replyText = "[Erro] Resposta invalida do servidor (HTTP " + std::to_string(httpCode) + ").";
        } else if (respJson.contains("error")) {
            std::string errMsg = respJson["error"].value("message", "Erro desconhecido na API.");
            replyText = "[Erro API " + std::to_string(httpCode) + "] " + errMsg;
        } else if (respJson.contains("candidates") && !respJson["candidates"].empty()) {
            auto& parts = respJson["candidates"][0]["content"]["parts"];
            for (const auto& part : parts) {
                if (part.contains("text")) {
                    replyText += part["text"].get<std::string>();
                }
            }
            replyText = CleanTextForScreen(replyText);
            success = true;
        } else {
            replyText = "[Aviso] O Gemini nao retornou texto para essa pergunta.";
        }
    }

    {
        std::lock_guard<std::mutex> lock(state->mtx);
        state->messages.push_back({false, replyText});
        if (success) {
            state->conversationHistory.push_back({
                {"role", "model"},
                {"parts", json::array({ {{"text", replyText}} })}
            });
            state->statusText = "Pronto";
        } else {
            if (!state->conversationHistory.empty()) {
                state->conversationHistory.erase(state->conversationHistory.end() - 1);
            }
            state->statusText = "Erro na ultima requisicao";
        }
        state->autoScrollBottom = true;
    }

    state->isRequesting = false;
}

static std::string OpenSwitchKeyboard() {
    SwkbdConfig kbd;
    Result rc = swkbdCreate(&kbd, 0);
    if (R_FAILED(rc)) return "";

    swkbdConfigMakePresetDefault(&kbd);
    swkbdConfigSetHeaderText(&kbd, "Gemini-NX");
    swkbdConfigSetSubText(&kbd, "Digite sua pergunta para o Gemini");
    swkbdConfigSetGuideText(&kbd, "Ex: Como passar dessa fase?");
    swkbdConfigSetOkButtonText(&kbd, "Enviar");

    char outText[1024] = {0};
    rc = swkbdShow(&kbd, outText, sizeof(outText));
    swkbdClose(&kbd);

    if (R_SUCCEEDED(rc)) {
        return std::string(outText);
    }
    return "";
}

static void DrawFilledRect(SDL_Renderer* renderer, int x, int y, int w, int h, SDL_Color color) {
    SDL_SetRenderDrawColor(renderer, color.r, color.g, color.b, color.a);
    SDL_Rect rect{x, y, w, h};
    SDL_RenderFillRect(renderer, &rect);
}

static void DrawTextSimple(SDL_Renderer* renderer, TTF_Font* font, const std::string& text,
                           int x, int y, SDL_Color color, int wrapWidth = 0) {
    if (text.empty()) return;
    SDL_Surface* surf = (wrapWidth > 0)
        ? TTF_RenderUTF8_Blended_Wrapped(font, text.c_str(), color, wrapWidth)
        : TTF_RenderUTF8_Blended(font, text.c_str(), color);
    if (!surf) return;

    SDL_Texture* tex = SDL_CreateTextureFromSurface(renderer, surf);
    if (tex) {
        SDL_Rect dst{x, y, surf->w, surf->h};
        SDL_RenderCopy(renderer, tex, nullptr, &dst);
        SDL_DestroyTexture(tex);
    }
    SDL_FreeSurface(surf);
}

int main(int argc, char* argv[]) {
    socketInitializeDefault();
    plInitialize(PlServiceType_User);
    curl_global_init(CURL_GLOBAL_DEFAULT);

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    SDL_Init(SDL_INIT_VIDEO);
    TTF_Init();

    SDL_Window* window = SDL_CreateWindow("Gemini-NX", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 1280, 720, SDL_WINDOW_SHOWN);
    SDL_Renderer* renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);

    PlFontData fontData;
    plGetSharedFontByType(&fontData, PlSharedFontType_Standard);
    SDL_RWops* rwMain = SDL_RWFromConstMem(fontData.address, fontData.size);
    TTF_Font* fontMain = TTF_OpenFontRW(rwMain, 1, 22);

    SDL_RWops* rwSmall = SDL_RWFromConstMem(fontData.address, fontData.size);
    TTF_Font* fontSmall = TTF_OpenFontRW(rwSmall, 1, 18);

    AppState state;
    bool hasValidKey = LoadConfig(state.config);
    if (!hasValidKey) {
        state.messages.push_back({
            false,
            "Bem-vindo ao Gemini-NX!

"
            "Falta apenas colocar sua API Key gratuita do Google AI Studio.
"
            "1. Conecte o Switch no PC/celular (DBI MTP ou FTP).
"
            "2. Abra o arquivo: sdmc:/switch/gemini-nx/config.json
"
            "3. Cole sua chave em "api_key" e aperte [X] aqui no app."
        });
        state.statusText = "Configuracao pendente";
    } else {
        state.messages.push_back({
            false,
            "Conectado ao modelo " + state.config.model + ".
Aperte [A] para digitar sua pergunta."
        });
    }

    const SDL_Color colBg         {13, 17, 23, 255};
    const SDL_Color colBar        {22, 27, 34, 255};
    const SDL_Color colUserBubble {28, 58, 94, 255};
    const SDL_Color colBotBubble  {33, 38, 45, 255};
    const SDL_Color colTextWhite  {240, 246, 252, 255};
    const SDL_Color colTextMuted  {139, 148, 158, 255};
    const SDL_Color colAccent     {88, 166, 255, 255};

    bool running = true;
    while (appletMainLoop() && running) {
        padUpdate(&pad);
        u64 kDown = padGetButtonsDown(&pad);
        u64 kHeld = padGetButtonsHeld(&pad);

        if (kDown & HidNpadButton_Plus) {
            running = false;
        }

        if ((kDown & HidNpadButton_A) && !state.isRequesting) {
            bool valid = false;
            {
                std::lock_guard<std::mutex> lock(state.mtx);
                valid = !state.config.apiKey.empty() && state.config.apiKey != "COLE_SUA_API_KEY_AQUI";
            }

            if (!valid) {
                std::lock_guard<std::mutex> lock(state.mtx);
                state.statusText = "Configure sua api_key em sdmc:/switch/gemini-nx/config.json";
            } else {
                std::string prompt = OpenSwitchKeyboard();
                if (!prompt.empty()) {
                    state.isRequesting = true;
                    std::thread(SendPromptWorker, &state, prompt).detach();
                }
            }
        }

        if ((kDown & HidNpadButton_Y) && !state.isRequesting) {
            std::lock_guard<std::mutex> lock(state.mtx);
            state.messages.clear();
            state.conversationHistory = json::array();
            state.scrollY = 0;
            state.statusText = "Historico limpo";
        }

        if ((kDown & HidNpadButton_X) && !state.isRequesting) {
            std::lock_guard<std::mutex> lock(state.mtx);
            if (LoadConfig(state.config)) {
                state.statusText = "Config carregada (" + state.config.model + ")";
                state.messages.push_back({false, "API Key carregada com sucesso! Aperte [A] para conversar."});
                state.autoScrollBottom = true;
            } else {
                state.statusText = "Chave ainda nao preenchida no config.json";
            }
        }

        int scrollDelta = 0;
        if (kHeld & (HidNpadButton_Down | HidNpadButton_StickLDown)) scrollDelta += 14;
        if (kHeld & (HidNpadButton_Up   | HidNpadButton_StickLUp))   scrollDelta -= 14;
        if (kDown & HidNpadButton_R) scrollDelta += 220;
        if (kDown & HidNpadButton_L) scrollDelta -= 220;

        if (scrollDelta != 0) {
            std::lock_guard<std::mutex> lock(state.mtx);
            state.autoScrollBottom = false;
            state.scrollY = std::clamp(state.scrollY + scrollDelta, 0, state.maxScrollY);
        }

        SDL_SetRenderDrawColor(renderer, colBg.r, colBg.g, colBg.b, 255);
        SDL_RenderClear(renderer);

        const int chatTop = 74;
        const int chatBottom = 650;
        const int chatViewportH = chatBottom - chatTop;

        SDL_Rect chatClip{0, chatTop, 1280, chatViewportH};
        SDL_RenderSetClipRect(renderer, &chatClip);

        {
            std::lock_guard<std::mutex> lock(state.mtx);
            int curY = chatTop + 12 - state.scrollY;
            int totalContentHeight = 12;

            for (const auto& msg : state.messages) {
                const int boxW = 960;
                const int padX = 20;
                const int padY = 14;
                const int textWrapW = boxW - (padX * 2);

                SDL_Surface* textSurf = msg.text.empty()
                    ? nullptr
                    : TTF_RenderUTF8_Blended_Wrapped(fontMain, msg.text.c_str(), colTextWhite, textWrapW);
                int textH = textSurf ? textSurf->h : 26;
                int boxH = textH + (padY * 2) + 26;
                int boxX = msg.isUser ? (1280 - boxW - 40) : 40;

                if (curY + boxH >= chatTop && curY <= chatBottom) {
                    DrawFilledRect(renderer, boxX, curY, boxW, boxH, msg.isUser ? colUserBubble : colBotBubble);
                    DrawTextSimple(renderer, fontSmall, msg.isUser ? "Voce" : "Gemini",
                                   boxX + padX, curY + 10, msg.isUser ? colAccent : colTextMuted);

                    if (textSurf) {
                        SDL_Texture* tex = SDL_CreateTextureFromSurface(renderer, textSurf);
                        if (tex) {
                            SDL_Rect dst{boxX + padX, curY + 36, textSurf->w, textSurf->h};
                            SDL_RenderCopy(renderer, tex, nullptr, &dst);
                            SDL_DestroyTexture(tex);
                        }
                    }
                }

                if (textSurf) SDL_FreeSurface(textSurf);

                curY += boxH + 16;
                totalContentHeight += boxH + 16;
            }

            state.maxScrollY = std::max(0, totalContentHeight - chatViewportH);
            if (state.autoScrollBottom) {
                state.scrollY = state.maxScrollY;
            }
        }

        SDL_RenderSetClipRect(renderer, nullptr);

        DrawFilledRect(renderer, 0, 0, 1280, 64, colBar);
        DrawTextSimple(renderer, fontMain, "Gemini-NX", 30, 18, colAccent);
        {
            std::lock_guard<std::mutex> lock(state.mtx);
            DrawTextSimple(renderer, fontSmall, state.statusText, 210, 21, colTextMuted);
            DrawTextSimple(renderer, fontSmall, state.config.model, 1020, 21, colTextMuted);
        }

        DrawFilledRect(renderer, 0, 656, 1280, 64, colBar);
        DrawTextSimple(renderer, fontSmall,
                       "[A] Perguntar    [Y] Limpar Chat    [X] Recarregar Config    [L/R ou Analogico] Rolar    [+] Sair",
                       30, 677, colTextWhite);

        SDL_RenderPresent(renderer);
    }

    TTF_CloseFont(fontMain);
    TTF_CloseFont(fontSmall);
    TTF_Quit();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();

    curl_global_cleanup();
    plExit();
    socketExit();
    return 0;
}
