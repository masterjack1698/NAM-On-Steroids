#pragma once

#include <string>
#include <vector>
#include "../NeuralAmpModelerCore/Dependencies/nlohmann/json.hpp"

namespace tone3000
{
  /** API origin. Must include "www": the bare domain answers with a 308 redirect and
   *  curl drops the Authorization header when following it, breaking authentication. */
  inline constexpr const char* kApiOrigin = "https://www.tone3000.com";

  struct ToneItem
  {
    int id = 0;
    std::string title;
    std::string gear;   // comma-separated gear names, from the API's "makes" field
    int downloads = 0;
    int modelsCount = 0; // models inside this tone's post; the browser row's expand hint
  };

  struct ModelItem
  {
    int id = 0;
    std::string name;
    std::string url;    // direct download URL of the .NAM file
  };

  struct ToneSearchResult
  {
    std::vector<ToneItem> tones;
    int totalCount = 0; // server-side match count, surfaced in the UI status line
    std::string error;  // empty on success
  };

  /** One page of a tone's models, plus the server-side total so the caller can tell
   *  when it has loaded every model of the post. */
  struct ToneModelResult
  {
    std::vector<ModelItem> models;
    int totalCount = 0;
    std::string error;
  };

  /** Thin, synchronous client for the Tone3000 Tone API.
   *  No key is bundled by design: provide the user's key via the constructor or
   *  setPublishableKey() (the browser UI persists it in ~/.tone3000_pub_key).
   *  Callers that must not block the UI thread (e.g. plugin overlays) should run
   *  these methods on a background worker and apply results on the main thread. */
  class Tone3000Client
  {
  public:
    Tone3000Client() = default;
    explicit Tone3000Client(std::string publishableKey);

    void setPublishableKey(std::string publishableKey) { mPublishableKey = std::move(publishableKey); }
    const std::string& publishableKey() const { return mPublishableKey; }

    /** Search the tone library. Returns whatever the API sent back; @p error is set on failure. */
    ToneSearchResult searchTones(const std::string& query, int page = 1);

    /** One page of the downloadable .NAM models belonging to a tone. The API pages at
     *  its own page size, so @p totalCount lets a caller keep loading until the post
     *  is exhausted. */
    ToneModelResult modelsForTone(int toneId, int page, std::string& error);

    /** Download @p url to @p destinationPath (parent directories are created as needed). */
    bool downloadModel(const std::string& url, const std::string& destinationPath, std::string& error);

    /** Make an arbitrary string safe to use as a file name. */
    static std::string sanitizeFileName(std::string name);

  private:
    std::string mPublishableKey;

    /** GET @p urlPath with Bearer auth and parse the JSON reply.
     *  On any failure returns a null value and fills @p error. */
    nlohmann::json getJson(const std::string& urlPath, std::string& error);
  };
}