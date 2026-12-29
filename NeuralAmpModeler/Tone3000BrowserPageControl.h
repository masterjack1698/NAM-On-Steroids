#pragma once

#include "NeuralAmpModelerControls.h"
#include "Tone3000Client.h"

#include <algorithm>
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
 *
 * Results are browsed by scrolling: the mouse wheel (and the arrow / PageUp /
 * PageDown keys) moves a window over the loaded buffer, and reaching the end of it
 * pulls the next page of results from the API, so the whole match count stays
 * reachable instead of only the first page.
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

    // Keyboard paging, as an alternative to the wheel: arrows step one row,
    // PageUp/PageDown step one screen.
    switch (key.VK)
    {
      case kVK_UP: return scrollTo(mScrollRow - 1);
      case kVK_DOWN: return scrollTo(mScrollRow + 1);
      case kVK_PRIOR: return scrollTo(mScrollRow - visibleRowCount());
      case kVK_NEXT: return scrollTo(mScrollRow + visibleRowCount());
      case kVK_HOME: return scrollTo(0);
      case kVK_END: return scrollTo(maxScrollRow());
    }
    return false;
  }

  void OnMouseWheel(float x, float y, const IMouseMod& mod, float d) override
  {
    if (d == 0.0f)
      return;
    // iPlug2 delivers a positive delta for scrolling up, matching the wheel's
    // natural direction (up = earlier results).
    scrollTo(mScrollRow + (d > 0.0f ? -1 : 1));
  }

  void HideAnimated(bool hide)
  {
    mWillHide = hide;
    if (!hide)
    {
      mHide = false;
      ForAllChildrenFunc([](int childIdx, IControl* pChild) { pChild->Hide(false); });
      fetchPage(mSearchQuery, 1, false);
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
        fetchPage(mSearchQuery, 1, false);
    }
    else if (target == kSearchEntry)
    {
      if (value != mSearchQuery)
      {
        mSearchQuery = value;
        fetchPage(value, 1, false);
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

    // Draw the slice of the loaded buffer that the scroll window covers, addressed
    // by screen position (rowArea) so the rows stay put while the offset moves.
    const int rows = visibleRowCount();
    int shown = 0;
    for (size_t i = static_cast<size_t>(mScrollRow); i < mTones.size() && shown < rows; ++i)
    {
      const auto& tone = mTones[i];
      const auto row = rowArea(shown);
      g.FillRect(IColor(255, 35, 35, 42), row);
      g.DrawRect(PluginColors::NAM_THEMECOLOR, row, nullptr, 2.0f);
      g.DrawText(rowTitle, tone.title.c_str(), row.GetPadded(-8.0f).GetFromTop(14.0f));

      WDL_String subtitle;
      subtitle.SetFormatted(256, "%s | %d downloads | click to download",
                            tone.gear.empty() ? "Unknown gear" : tone.gear.c_str(), tone.downloads);
      g.DrawText(rowSubtitle, subtitle.Get(), row.GetPadded(-8.0f).GetFromBottom(12.0f));
      ++shown;
    }

    if (mTones.empty())
    {
      const IText hint(13.0f, COLOR_WHITE, "Roboto-Regular", EAlign::Center, EVAlign::Middle);
      g.DrawText(hint, "Type a search query above and press Enter", list);
    }
    else if (static_cast<int>(mTones.size()) > rows)
      drawScrollIndicator(g, list, rows);

    const IText statusText(11.0f, COLOR_WHITE, "Roboto-Regular", EAlign::Center, EVAlign::Middle);
    g.DrawText(statusText, statusLine().c_str(), statusArea());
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

    // Screen row i is buffer row mScrollRow + i: the click must download the tone
    // the user is looking at, not the head of the buffer.
    for (int i = 0; i < visibleRowCount(); ++i)
    {
      const size_t bufferIndex = static_cast<size_t>(mScrollRow) + static_cast<size_t>(i);
      if (bufferIndex >= mTones.size())
        break;
      if (rowArea(i).Contains(x, y))
      {
        startDownload(mTones[bufferIndex]);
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
    int searchGeneration = 0; // bumped per fetch; only the newest worker may publish
    std::string status;
    bool hasTones = false;
    std::vector<tone3000::ToneItem> tones; // one page of results, ready to be merged
    bool append = false;                   // merge into the buffer instead of replacing it
    int page = 0;                          // page number the published results came from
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

  /** Last row the scroll window can sit on without showing an empty row below it. */
  int maxScrollRow() const
  {
    return std::max(0, static_cast<int>(mTones.size()) - visibleRowCount());
  }

  /** Move the scroll window, clamped to the loaded buffer. Returns whether the view
   *  moved, so key handlers can report the event as handled. Reaching the end of the
   *  buffer pulls the next page of results. */
  bool scrollTo(int row)
  {
    if (mTones.empty())
      return false;
    const int clamped = std::clamp(row, 0, maxScrollRow());
    if (clamped == mScrollRow)
      return false;
    mScrollRow = clamped;
    SetDirty(true);
    maybeLoadMore();
    return true;
  }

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

  /** Thin position indicator on the right edge of the list, drawn only when the loaded
   *  buffer is taller than the viewport, so scrolling reads as visible. */
  void drawScrollIndicator(IGraphics& g, const IRECT& list, int rows) const
  {
    const auto track = IRECT(list.R - 5.0f, list.T, list.R, list.B);
    g.FillRect(IColor(255, 255, 255, 40), track);

    const int total = static_cast<int>(mTones.size());
    const int maxScroll = maxScrollRow();
    const float thumbHeight = std::max(16.0f, track.H() * static_cast<float>(rows) / static_cast<float>(total));
    const float top = maxScroll > 0
                        ? track.T + (track.H() - thumbHeight) * static_cast<float>(mScrollRow) / static_cast<float>(maxScroll)
                        : track.T;
    g.FillRect(PluginColors::NAM_THEMECOLOR, IRECT(track.L, top, track.R, top + thumbHeight));
  }

  /** Status line plus where the scroll window sits inside the loaded buffer, so the
   *  paging behaviour is visible rather than implied. */
  std::string statusLine() const
  {
    if (mTones.empty())
      return mStatus;

    const int rows = visibleRowCount();
    const int total = static_cast<int>(mTones.size());
    WDL_String line;
    line.SetFormatted(256, "%s | rows %d-%d of %d%s", mStatus.c_str(), mScrollRow + 1,
                      std::min(mScrollRow + rows, total), total,
                      total > rows ? " | scroll for more" : "");
    return line.Get();
  }

  // --- background jobs ---

  /** Fetch one page of @p query. @p append false starts a fresh list (new query, new
   *  key, or reopening the page) and drops whatever is loaded; true adds this page to
   *  the buffer so scrolling can walk past the results loaded so far. The worker only
   *  writes to the shared JobState — pollResults() merges it on the UI thread. */
  void fetchPage(const std::string& query, int page, bool append)
  {
    const bool canFetch = !query.empty() && !mApiKey.empty();
    const std::string status = !canFetch
      ? std::string(mApiKey.empty() ? "Add your API key (left bar) before searching"
                                   : "Type a search query first")
      : append ? std::string("Loading more results...")
               : std::string("Searching Tone3000 for \"") + query + "\"...";

    auto state = mState;
    int generation = 0;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      generation = ++state->searchGeneration;
      state->status = status;
      state->append = append;
      state->page = page;
      // Invalidate previously published results immediately. Otherwise a superseded
      // worker can publish after this fetch was submitted.
      state->hasTones = false;
      state->tones.clear();
      if (!append)
        state->totalCount = 0;
    }

    // Update the visible state on the UI thread right away. A fresh list must not keep
    // the previous query's rows on screen, and its scroll window starts at the top.
    if (!append)
    {
      mTones.clear();
      mTotalCount = 0;
      mScrollRow = 0;
      mLoadedPage = 0;
      mReachedEnd = false;
    }
    mStatus = status;
    SetDirty(true);

    if (!canFetch)
      return;
    mLoadingMore = append; // mark a page in flight only once a request is actually sent

    state->searchInFlight.fetch_add(1); // keep the panel dirty (and pollResults running) until the worker reports back

    tone3000::Tone3000Client client = mClient; // copy: the worker must not touch control members
    std::thread([state, client, query, page, append, generation]() mutable {
      auto result = client.searchTones(query, page);
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (generation == state->searchGeneration)
        {
          state->hasTones = result.error.empty();
          if (state->hasTones)
          {
            state->tones = result.tones;
            if (result.totalCount > 0)
              state->totalCount = result.totalCount;
            state->status = append
                              ? (result.tones.empty() ? std::string("No more results to load")
                                                      : std::to_string(result.tones.size()) + " more results loaded")
                              : std::to_string(result.totalCount) + " tones found for \"" + query + "\"";
          }
          else
            state->status = result.error;
        }
      }
      state->resultVersion.fetch_add(1); // signal "a fetch finished" even if it was superseded, so the flag is reaped
      state->searchInFlight.fetch_sub(1);
    }).detach();
  }

  /** Pull the next page when the scroll window reaches the end of the loaded buffer.
   *  Only one page is ever in flight, so a fast scroll cannot fan out requests. */
  void maybeLoadMore()
  {
    if (mLoadingMore || mReachedEnd || mApiKey.empty() || mSearchQuery.empty())
      return;
    if (mScrollRow + visibleRowCount() < static_cast<int>(mTones.size()))
      return; // rows left to show from what is already loaded
    if (mTotalCount > 0 && static_cast<int>(mTones.size()) >= mTotalCount)
      return; // every match is already loaded
    fetchPage(mSearchQuery, mLoadedPage + 1, true);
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
    bool listApplied = false;
    if (state->hasTones)
    {
      state->hasTones = false;
      const bool append = state->append;
      if (append)
        mTones.insert(mTones.end(), state->tones.begin(), state->tones.end());
      else
        mTones = state->tones;
      if (append && state->tones.empty())
        mReachedEnd = true; // the API has nothing past what is loaded
      if (state->totalCount > 0)
        mTotalCount = state->totalCount;
      mLoadedPage = state->page;
      listApplied = true;
    }
    mLoadingMore = false; // this fetch is done, whatever it published
    mAppliedResultVersion = state->resultVersion.load(); // mark everything published as applied
    if (statusChanged || listApplied)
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
  std::vector<tone3000::ToneItem> mTones; // every page loaded so far, in order
  int mTotalCount = 0;
  int mScrollRow = 0;        // first loaded row shown at the top of the list
  int mLoadedPage = 0;       // last API page merged into the buffer
  bool mLoadingMore = false; // a page fetch is in flight, so scrolling stacks no requests
  bool mReachedEnd = false;  // the API reported nothing past the loaded buffer
  std::string mStatus = "Type a search query and press Enter";
  bool mWillHide = false;
  int mTextEntryTarget = kTextEntryNone; // which bar owns the open text entry (UI thread only)
  int mAppliedResultVersion = 0; // last resultVersion seen by pollResults (UI thread only)
  std::shared_ptr<JobState> mState = std::make_shared<JobState>();
};