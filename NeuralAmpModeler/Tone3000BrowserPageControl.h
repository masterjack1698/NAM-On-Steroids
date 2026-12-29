#pragma once

#include "NeuralAmpModelerControls.h"
#include "Tone3000Client.h"

#include <atomic>
#include <cstdlib>
#include <functional>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

/**
 * Tone3000 cloud browser overlay page.
 *
 * Rendering is fully opaque and layered: base UI -> panel background -> panel controls.
 * The API key and search query bars open iPlug2's internal text entry control when
 * clicked. The typed value arrives via OnTextEntryCompletion and is applied on
 * Return, or when the edit is dismissed by a click outside its box.
 *
 * All network traffic runs on short-lived background threads. Workers never touch
 * this control — they only write to the shared JobState — and the UI thread picks
 * results up in pollResults(), called from IsDirty() once per frame. Status and
 * errors are surfaced on the panel's status line instead of a log.
 */
class Tone3000BrowserPageControl : public IContainerBaseWithNamedChildren
{
public:
  Tone3000BrowserPageControl(const IRECT& bounds, ISVG closeSVG,
                             std::function<void(const std::string& filePath)> onModelDownloaded)
    : IContainerBaseWithNamedChildren(bounds)
    , mCloseSVG(std::move(closeSVG))
    , mOnModelDownloaded(std::move(onModelDownloaded))
  {
    mIgnoreMouse = false;
    loadSavedApiKey();
  }

  bool OnKeyDown(float x, float y, const IKeyPress& key) override
  {
    if (key.VK == kVK_ESCAPE)
    {
      HideAnimated(true);
      return true;
    }
    return false;
  }

  void HideAnimated(bool hide)
  {
    mWillHide = hide;
    if (!hide)
    {
      mHide = false;
      ForAllChildrenFunc([](int childIdx, IControl* pChild) { pChild->Hide(false); });
      startSearch(mSearchQuery);
    }
    else
    {
      ForAllChildrenFunc([hide](int childIdx, IControl* pChild) { pChild->Hide(hide); });
    }

    SetAnimation(
      [&](IControl* pCaller) {
        const auto progress = static_cast<float>(pCaller->GetAnimationProgress());
        SetBlend(IBlend(EBlend::Default, mWillHide ? 1.0f - progress : progress));
        if (progress > 1.0f)
        {
          pCaller->OnEndAnimation();
          IContainerBase::Hide(mWillHide);
          GetUI()->SetAllControlsDirty();
        }
      },
      160);
    SetDirty(true);
  }

  /** Pick up finished background-job results. Called from IsDirty() every frame,
   *  i.e. always on the UI thread; skips the frame if a worker holds the lock.
   *  Returns true while a search is in flight or a result has not been applied yet,
   *  so iPlug2 keeps redrawing (and re-running pollResults) until the worker reports. */
  bool IsDirty() override
  {
    pollResults();
    return IControl::IsDirty()
        || mState->searchInFlight.load() > 0
        || mState->resultVersion.load() > mAppliedResultVersion;
  }

  void OnTextEntryCompletion(const char* str, int valIdx) override
  {
    // Capture and clear the target before doing anything else, so an empty or
    // abandoned edit cannot leave a stale target behind.
    const int target = mTextEntryTarget;
    mTextEntryTarget = kTextEntryNone;
    if (str == nullptr)
      return;

    const std::string value = trimmedCopy(str);
    if (value.empty())
      return;

    // The entry was created with kNoValIdx (this control owns no parameters), so the
    // valIdx argument is not a parameter index; target says which bar the committed
    // text belongs to.
    if (target == kApiKeyEntry)
    {
      const bool keyChanged = value != mApiKey;
      saveApiKey(value);
      // Only re-search when the key actually changed: committing an unchanged key
      // must not relaunch the current query, which would look like the click alone
      // had triggered a search.
      if (keyChanged)
        startSearch(mSearchQuery);
    }
    else if (target == kSearchEntry)
    {
      if (value != mSearchQuery)
      {
        mSearchQuery = value;
        startSearch(value);
      }
    }
  }

  void OnAttached() override
  {
    auto closeAction = [](IControl* pCaller) {
      static_cast<Tone3000BrowserPageControl*>(pCaller->GetParent())->HideAnimated(true);
    };
    AddNamedChildControl(
      new NAMSquareButtonControl(CornerButtonArea(GetRECT()), closeAction, mCloseSVG), "Close");
  }

  void Draw(IGraphics& g) override
  {
    // Layer 1: opaque fill covering the base UI completely.
    g.FillRect(IColor(255, 18, 18, 22), GetRECT());

    // Layer 2: the panel's own background children.
    IContainerBase::Draw(g);

    // Layer 3: panel controls — every element solid, no transparency.
    const IText titleText(22.0f, COLOR_WHITE, "Michroma-Regular", EAlign::Center, EVAlign::Middle);
    g.DrawText(titleText, "TONE3000 CLOUD BROWSER", contentArea().GetFromTop(40.0f));

    const std::string keyLabel = mApiKey.empty() ? "add your API key" : maskSecret(mApiKey);
    drawInputBar(g, apiKeyArea(), keyLabel);
    drawInputBar(g, searchArea(), mSearchQuery);

    const auto list = listArea();
    const IText rowTitle(14.0f, COLOR_WHITE, "Roboto-Regular", EAlign::Near, EVAlign::Middle);
    const IText rowSubtitle(11.0f, COLOR_WHITE, "Roboto-Regular", EAlign::Near, EVAlign::Middle);

    int rowIndex = 0;
    for (const auto& tone : mTones)
    {
      if (rowIndex >= visibleRowCount())
        break;
      const auto row = rowArea(rowIndex);
      g.FillRect(IColor(255, 35, 35, 42), row);
      g.DrawRect(PluginColors::NAM_THEMECOLOR, row, nullptr, 2.0f);
      g.DrawText(rowTitle, tone.title.c_str(), row.GetPadded(-8.0f).GetFromTop(14.0f));

      WDL_String subtitle;
      subtitle.SetFormatted(256, "%s | %d downloads | click to download",
                            tone.gear.empty() ? "Unknown gear" : tone.gear.c_str(), tone.downloads);
      g.DrawText(rowSubtitle, subtitle.Get(), row.GetPadded(-8.0f).GetFromBottom(12.0f));
      ++rowIndex;
    }

    if (mTones.empty())
    {
      const IText hint(13.0f, COLOR_WHITE, "Roboto-Regular", EAlign::Center, EVAlign::Middle);
      g.DrawText(hint, "Type a search query above and press Enter", list);
    }

    const IText statusText(11.0f, COLOR_WHITE, "Roboto-Regular", EAlign::Center, EVAlign::Middle);
    g.DrawText(statusText, mStatus.c_str(), statusArea());
  }

  void OnMouseDown(float x, float y, const IMouseMod& mod) override
  {
    IContainerBase::OnMouseDown(x, y, mod);

    // iPlug2's internal text entry control (attached by the plugin) owns the whole
    // edit lifecycle: it draws the box over the bar, takes the keystrokes, and
    // commits on Return or on a click outside the box. While an edit is open,
    // IGraphics::GetMouseControl hands every mouse and key event to that control,
    // so this method is not reached: a click can neither re-open a second edit nor
    // fire a search. Only an edit that is not open reaches the bars below.
    if (apiKeyArea().Contains(x, y))
    {
      mTextEntryTarget = kApiKeyEntry;
      GetUI()->CreateTextEntry(*this, entryStyle(), apiKeyArea(), mApiKey.c_str(), kNoValIdx);
      return;
    }

    if (searchArea().Contains(x, y))
    {
      mTextEntryTarget = kSearchEntry;
      GetUI()->CreateTextEntry(*this, entryStyle(), searchArea(), mSearchQuery.c_str(), kNoValIdx);
      return;
    }

    for (int i = 0; i < visibleRowCount() && i < static_cast<int>(mTones.size()); ++i)
    {
      if (rowArea(i).Contains(x, y))
      {
        startDownload(mTones[i]);
        return;
      }
    }
  }

private:
  // Identifies which bar owns the open text entry. This control owns no parameters
  // (NVals() == 1), so CreateTextEntry is always called with kNoValIdx to keep iPlug2
  // out of its parameter-valued code path — passing 1/2 there read mVals[1]/mVals[2]
  // out of bounds and made the commit path non-deterministic. The field being edited
  // is tracked here instead (set on the UI thread in OnMouseDown) and read back in
  // OnTextEntryCompletion.
  enum : int { kTextEntryNone = 0, kApiKeyEntry = 1, kSearchEntry = 2 };
  static constexpr float kRowHeight = 42.0f;
  static constexpr float kRowStep = 48.0f;

  /** State shared between the UI thread and background workers. Workers only ever
   *  touch this state (never the control), so an in-flight job stays safe even if
   *  the page were destroyed while it runs. */
  struct JobState
  {
    std::mutex mutex;
    bool downloadBusy = false;
    int searchGeneration = 0; // bumped per search; only the newest worker may publish
    std::string status;
    bool hasTones = false;
    std::vector<tone3000::ToneItem> tones;
    int totalCount = 0;
    std::string downloadedPath;
    // In-flight search counter and a publish version. Together they let IsDirty()
    // keep the panel redrawing (and pollResults() running) until every worker has
    // reported back, so results launched on an idle panel are not missed.
    std::atomic<int> searchInFlight{0};
    std::atomic<int> resultVersion{0};
  };

  // --- layout: pure functions of GetRECT(), shared by Draw() and OnMouseDown() ---

  IRECT contentArea() const { return GetRECT().GetPadded(-30.0f); }
  IRECT topBarArea() const { return contentArea().GetReducedFromTop(45.0f).GetFromTop(36.0f); }
  IRECT apiKeyArea() const
  {
    const auto bar = topBarArea();
    return bar.GetFromLeft(bar.W() * 0.48f);
  }
  IRECT searchArea() const
  {
    const auto bar = topBarArea();
    return bar.GetFromRight(bar.W() * 0.50f);
  }
  IRECT listArea() const { return contentArea().GetReducedFromTop(95.0f).GetReducedFromBottom(34.0f); }
  IRECT statusArea() const { return contentArea().GetFromBottom(26.0f); }
  IRECT rowArea(int index) const
  {
    const auto list = listArea();
    return IRECT(list.L, list.T + index * kRowStep, list.R, list.T + index * kRowStep + kRowHeight);
  }
  int visibleRowCount() const { return static_cast<int>(listArea().H() / kRowStep); }

  // --- drawing helpers ---

  /** Style for the inline edit box: opaque and on-theme, matching drawInputBar's
   *  fill so the field reads as part of the panel while it is being edited. */
  IText entryStyle() const
  {
    return IText(14.0f, COLOR_WHITE, "Roboto-Regular").WithTEColors(IColor(255, 35, 35, 42), COLOR_WHITE);
  }

  void drawInputBar(IGraphics& g, const IRECT& area, const std::string& value)
  {
    g.FillRect(IColor(255, 35, 35, 42), area);
    g.DrawRect(PluginColors::NAM_THEMECOLOR, area, nullptr, 2.0f);
    const auto inner = area.GetPadded(-6.0f);
    const IText valueText(12.0f, COLOR_WHITE, "Roboto-Regular", EAlign::Near, EVAlign::Middle);
    const IText hintText(10.0f, COLOR_WHITE, "Roboto-Regular", EAlign::Far, EVAlign::Middle);
    g.DrawText(valueText, ellipsized(value, 18).c_str(), inner.GetFromLeft(inner.W() * 0.55f));
    g.DrawText(hintText, "(click to edit)", inner);
  }

  // --- background jobs ---

  void startSearch(const std::string& query)
  {
    const bool canSearch = !query.empty() && !mApiKey.empty();
    const std::string status = canSearch
      ? std::string("Searching Tone3000 for \"") + query + "\"..."
      : std::string(mApiKey.empty() ? "Add your API key (left bar) before searching"
                                   : "Type a search query first");

    auto state = mState;
    int generation = 0;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      generation = ++state->searchGeneration;
      state->status = status;
      // Invalidate the previous query's published results immediately. Otherwise an
      // older result can be applied after a newer query was submitted.
      state->hasTones = false;
      state->tones.clear();
      state->totalCount = 0;
    }

    // Update the visible state on the UI thread right away, and remove the old
    // rows so a superseded search cannot leave the default query's list on screen.
    mTones.clear();
    mTotalCount = 0;
    mStatus = status;
    SetDirty(true);

    if (!canSearch)
      return;

    state->searchInFlight.fetch_add(1); // keep the panel dirty (and pollResults running) until the worker reports back

    tone3000::Tone3000Client client = mClient; // copy: the worker must not touch control members
    std::thread([state, client, query, generation]() mutable {
      auto result = client.searchTones(query);
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (generation == state->searchGeneration)
        {
          state->status = result.error.empty()
                            ? std::to_string(result.totalCount) + " tones found for \"" + query + "\""
                            : result.error;
          state->hasTones = result.error.empty();
          if (state->hasTones)
          {
            state->tones = result.tones;
            state->totalCount = result.totalCount;
          }
        }
      }
      state->resultVersion.fetch_add(1); // signal "a search finished" even if it was superseded, so the flag is reaped
      state->searchInFlight.fetch_sub(1);
    }).detach();
  }

  void startDownload(const tone3000::ToneItem& tone)
  {
    auto state = mState;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->downloadBusy)
        return; // one download at a time; the panel closes after a success
      state->downloadBusy = true;
      state->status = "Downloading \"" + tone.title + "\"...";
    }

    tone3000::Tone3000Client client = mClient;
    std::thread([state, client, tone]() mutable {
      std::string error;
      auto models = client.modelsForTone(tone.id, error);
      std::lock_guard<std::mutex> lock(state->mutex);
      state->downloadBusy = false;
      if (models.empty())
      {
        state->status = error.empty() ? "No downloadable models found" : error;
        return;
      }

      std::string fileName = tone3000::Tone3000Client::sanitizeFileName(models[0].name);
      if (fileName.size() < 4 || fileName.compare(fileName.size() - 4, 4, ".nam") != 0)
        fileName += ".nam";
      const std::string destination = modelDirectory() + "/" + fileName;

      if (client.downloadModel(models[0].url, destination, error))
      {
        state->downloadedPath = destination;
        state->status = "Downloaded " + fileName;
      }
      else
        state->status = error.empty() ? "Download failed" : error;
    }).detach();
  }

  void pollResults()
  {
    auto state = mState;
    std::unique_lock<std::mutex> lock(state->mutex, std::try_to_lock);
    if (!lock.owns_lock())
      return; // worker is writing; try again next frame

    if (!state->downloadedPath.empty())
    {
      auto path = state->downloadedPath;
      state->downloadedPath.clear();
      if (mOnModelDownloaded)
        mOnModelDownloaded(path);
      HideAnimated(true);
      return;
    }

    const bool statusChanged = mStatus != state->status;
    mStatus = state->status;
    bool tonesApplied = false;
    if (state->hasTones)
    {
      state->hasTones = false;
      mTones = state->tones;
      mTotalCount = state->totalCount;
      tonesApplied = true;
    }
    mAppliedResultVersion = state->resultVersion.load(); // mark everything published as applied
    if (statusChanged || tonesApplied)
      SetDirty(true); // one-shot redraw; a stale flag would spin the UI at 60 fps
  }

  // --- API key persistence (~/.tone3000_pub_key) ---

  static std::string homeDirectory()
  {
    const char* home = std::getenv("HOME");
    return home ? std::string(home) : std::string(".");
  }

  static std::string keyFilePath() { return homeDirectory() + "/.tone3000_pub_key"; }
  static std::string modelDirectory() { return homeDirectory() + "/Documents/Tone3000/Models"; }

  void loadSavedApiKey()
  {
    std::ifstream saved(keyFilePath());
    std::string key;
    if (saved.is_open())
      std::getline(saved, key);
    key = trimmedCopy(key);
    if (!key.empty())
    {
      mApiKey = key;
      mClient.setPublishableKey(key);
    }
    else
      mStatus = "Click the left bar to add your Tone3000 API key";
  }

  void saveApiKey(const std::string& key)
  {
    mApiKey = key;
    mClient.setPublishableKey(key);
    std::ofstream saved(keyFilePath());
    if (saved.is_open())
      saved << key;
  }

  static std::string trimmedCopy(std::string value)
  {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
      return {};
    value.erase(0, first);
    value.erase(value.find_last_not_of(" \t\r\n") + 1);
    return value;
  }

  static std::string maskSecret(std::string value)
  {
    if (value.size() <= 16)
      return value;
    return value.substr(0, 8) + "..." + value.substr(value.size() - 4);
  }

  static std::string ellipsized(std::string value, size_t maxChars)
  {
    if (value.size() <= maxChars)
      return value;
    return value.substr(0, maxChars - 3) + "...";
  }

  // --- members ---

  ISVG mCloseSVG;
  std::function<void(const std::string&)> mOnModelDownloaded;
  tone3000::Tone3000Client mClient;
  std::string mApiKey;
  std::string mSearchQuery = "marshall";
  std::vector<tone3000::ToneItem> mTones;
  int mTotalCount = 0;
  std::string mStatus = "Type a search query and press Enter";
  bool mWillHide = false;
  int mTextEntryTarget = kTextEntryNone; // which bar owns the open text entry (UI thread only)
  int mAppliedResultVersion = 0; // last resultVersion seen by pollResults (UI thread only)
  std::shared_ptr<JobState> mState = std::make_shared<JobState>();
};