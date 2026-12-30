#include "Tone3000Client.h"

#include <cctype>
#include <cstdio>
#include <filesystem>
#include <memory>

namespace tone3000
{
  namespace
  {
    /** Percent-encode everything except the RFC 3986 unreserved characters, so queries
     *  are safe both inside the URL and inside the shell command we build. */
    std::string urlEncode(const std::string& value)
    {
      static const char kHex[] = "0123456789ABCDEF";
      std::string encoded;
      encoded.reserve(value.size());
      for (unsigned char c : value)
      {
        if (std::isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~')
          encoded += static_cast<char>(c);
        else
        {
          encoded += '%';
          encoded += kHex[c >> 4];
          encoded += kHex[c & 0x0F];
        }
      }
      return encoded;
    }

    /** Quote @p value as a single literal POSIX shell argument. */
    std::string shellQuote(const std::string& value)
    {
      std::string quoted = "'";
      for (char c : value)
      {
        if (c == '\'')
          quoted += "'\\''";
        else
          quoted += c;
      }
      quoted += "'";
      return quoted;
    }

    /** Run @p command and capture its combined stdout/stderr output. */
    std::string runCaptured(const std::string& command)
    {
      std::string output;
      char buffer[512];
      std::unique_ptr<FILE, decltype(&pclose)> pipe(popen(command.c_str(), "r"), pclose);
      if (!pipe)
        return {};
      while (fgets(buffer, static_cast<int>(sizeof(buffer)), pipe.get()) != nullptr)
        output += buffer;
      return output;
    }
  }

  Tone3000Client::Tone3000Client(std::string publishableKey)
    : mPublishableKey(std::move(publishableKey))
  {
  }

  nlohmann::json Tone3000Client::getJson(const std::string& urlPath, std::string& error)
  {
    if (mPublishableKey.empty())
    {
      error = "Tone3000 API key is not set";
      return {};
    }

    const std::string url = std::string(kApiOrigin) + urlPath;
    const std::string command =
      "curl -sS -L --connect-timeout 10 --max-time 60 "
      "-H " + shellQuote("Authorization: Bearer " + mPublishableKey) + " "
      "-H " + shellQuote("Accept: application/json") + " " + shellQuote(url) +
      " 2>&1";

    nlohmann::json response;
    try {
      response = nlohmann::json::parse(runCaptured(command));
    }
    catch (...) {
      error = "Tone3000 returned no usable response (network, key or server error)";
      return {};
    }

    if (response.contains("error"))
    {
      const auto& e = response["error"];
      error = e.is_string() ? e.get<std::string>() : e.dump();
      return {};
    }
    return response;
  }

  ToneSearchResult Tone3000Client::searchTones(const std::string& query, int page)
  {
    ToneSearchResult result;
    std::string error;
    // The endpoint's search filter is named "query", not "q": a request carrying "q"
    // is silently ignored and returns the unfiltered catalogue, so every search would
    // report the same total and the same first page.
    auto response = getJson("/api/v1/tones/search?query=" + urlEncode(query) +
                              "&page=" + std::to_string(page), error);
    if (response.is_null())
    {
      result.error = error.empty() ? "Search failed" : error;
      return result;
    }

    const nlohmann::json* items = nullptr;
    if (response.is_array())
      items = &response;
    else if (response.contains("data") && response["data"].is_array())
      items = &response["data"];
    if (items == nullptr)
    {
      result.error = "Unexpected response shape from Tone3000";
      return result;
    }

    if (response.is_object())
      result.totalCount = response.value("total", 0);

    for (const auto& item : *items)
    {
      if (!item.is_object())
        continue;
      ToneItem tone;
      tone.id = item.value("id", 0);
      tone.title = item.value("title", item.value("name", "Untitled"));
      tone.downloads = item.value("downloads_count", item.value("downloads", 0));
      tone.modelsCount = item.value("models_count", 0); // models nested in the tone's post

      // "makes" carries the real gear (e.g. "Marshall JTM-100"); "gear" is only a category.
      if (item.contains("makes") && item["makes"].is_array())
      {
        for (const auto& make : item["makes"])
        {
          std::string makeName;
          if (make.is_string())
            makeName = make.get<std::string>();
          else if (make.contains("name") && make["name"].is_string())
            makeName = make["name"].get<std::string>();
          if (!makeName.empty())
          {
            if (!tone.gear.empty())
              tone.gear += ", ";
            tone.gear += makeName;
          }
        }
      }
      if (tone.gear.empty())
        tone.gear = item.value("gear", "");

      result.tones.push_back(std::move(tone));
    }
    return result;
  }

  ToneModelResult Tone3000Client::modelsForTone(int toneId, int page, std::string& error)
  {
    ToneModelResult result;
    auto response = getJson("/api/v1/models?tone_id=" + std::to_string(toneId) + "&page=" + std::to_string(page), error);
    if (response.is_null())
      return result;

    // Same envelope as the search endpoint: a paged object with "data", or a bare list.
    const nlohmann::json* items = nullptr;
    if (response.is_array())
      items = &response;
    else if (response.contains("data") && response["data"].is_array())
    {
      if (response.contains("total") && response["total"].is_number_integer())
        result.totalCount = response["total"].get<int>();
      items = &response["data"];
    }
    else if (response.contains("models") && response["models"].is_array())
      items = &response["models"];
    else
    {
      error = "Unexpected response shape from Tone3000";
      return result;
    }

    for (const auto& item : *items)
    {
      if (!item.is_object())
        continue;
      ModelItem model;
      model.id = item.value("id", 0);
      model.name = item.value("name", item.value("filename", item.value("title", "model")));
      model.url = item.value("model_url", item.value("url", item.value("download_url", "")));
      if (!model.url.empty())
        result.models.push_back(std::move(model));
    }
    return result;
  }

  bool Tone3000Client::downloadModel(const std::string& url, const std::string& destinationPath, std::string& error)
  {
    if (mPublishableKey.empty())
    {
      error = "Tone3000 API key is not set";
      return false;
    }

    std::error_code ignored;
    std::filesystem::create_directories(std::filesystem::path(destinationPath).parent_path(), ignored);

    const std::string command =
      "curl -sS -L -f --connect-timeout 15 --max-time 180 "
      "-H " + shellQuote("Authorization: Bearer " + mPublishableKey) + " "
      "-o " + shellQuote(destinationPath) + " " + shellQuote(url) +
      " 2>&1";

    FILE* raw = popen(command.c_str(), "r");
    if (raw == nullptr)
    {
      error = "Could not start the download";
      return false;
    }

    // Drain curl's output so it never blocks on a full pipe, then collect its exit status.
    char buffer[512];
    while (fgets(buffer, static_cast<int>(sizeof(buffer)), raw) != nullptr) {}
    const int status = pclose(raw);

    if (status != 0 || !std::filesystem::exists(destinationPath))
    {
      std::filesystem::remove(destinationPath, ignored);
      error = "Download failed (connection, server or API key)";
      return false;
    }
    return true;
  }

  std::string Tone3000Client::sanitizeFileName(std::string name)
  {
    for (auto& c : name)
    {
      const bool keep = std::isalnum(static_cast<unsigned char>(c)) ||
                        c == ' ' || c == '-' || c == '_' || c == '.';
      if (!keep)
        c = '_';
    }
    if (name.size() > 64)
      name.resize(64);
    if (name.empty())
      name = "tone3000_model";
    return name;
  }
}