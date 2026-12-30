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
#include <utility>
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
                             std::function<void(const std::string& filePath)> onModelDownloaded,
                             std::function<std::vector<NAMLibraryFolderEntry>()> getFolders,
                             std::function<std::string()> getDownloadFolder,
                             std::function<void(const std::string&)> setDownloadFolder)
    : IContainerBaseWithNamedChildren(bounds)
    , mCloseSVG(std::move(closeSVG))
    , mOnModelDownloaded(std::move(onModelDownloaded))
    , mGetFolders(std::move(getFolders))
    , mGetDownloadFolder(std::move(getDownloadFolder))
    , mSetDownloadFolder(std::move(setDownloadFolder))
  {
    mIgnoreMouse = false;
    loadSavedApiKey();
    refreshDownloadFolder();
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
    // natural direction (up = earlier results). The two lists are independent
    // viewports: a wheel over the open post's tray scrolls that tray alone, and only
    // hands the event to the whole list when the tray has nothing left to scroll
    // (all its models fit, or no post is open). Scrolling the tray to its end pulls
    // the post's next page of models.
    if (trayContains(y) && maxModelScrollRow() > 0)
    {
      scrollToModel(mModelScroll + (d > 0.0f ? -1 : 1));
      return;
    }
    scrollTo(mScrollRow + (d > 0.0f ? -1 : 1));
  }

  void HideAnimated(bool hide)
  {
    mWillHide = hide;
    if (!hide)
    {
      mHide = false;
      ForAllChildrenFunc([](int childIdx, IControl* pChild) { pChild->Hide(false); });
      // This page scrolls two lists, so it asks for a taller window before drawing:
      // the extra rows go to the result list and to the open post's tray.
      ResizeForPage(true);
      // Reopening the panel starts the query fresh; fetchPage(false) resets the
      // buffer and its scroll window, and pollResults() drops any expanded post.
      fetchPage(mSearchQuery, 1, false);
      // Pull the plug-in's persisted download-folder choice so the selector and the
      // download worker show the folder the user last picked.
      refreshDownloadFolder();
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
          // Shrink only once the panel has finished fading out, so it does not jump to
          // the smaller window in the middle of the fade.
          if (mWillHide)
            ResizeForPage(false);
          IContainerBase::Hide(mWillHide);
          GetUI()->SetAllControlsDirty();
        }
      },
      160);
    SetDirty(true);
  }

  /** Ask the host for a window sized for this page: taller while it is open, back to
   *  the plug-in's normal proportions once it closes. The host may decline the resize;
   *  the page then simply draws in the window it already has, and closing restores the
   *  normal size either way, so nothing depends on the host agreeing. */
  void ResizeForPage(bool open)
  {
    IGraphics* pUI = GetUI();
    if (pUI == nullptr)
      return;

    const int height = open ? PLUG_BROWSER_HEIGHT : PLUG_HEIGHT;
    if (pUI->Width() == PLUG_WIDTH && pUI->Height() == height)
      return;

    pUI->Resize(PLUG_WIDTH, height, pUI->GetDrawScale(), true);
  }

  /** Follow every window resize: the page fills the window and all of its layout is
   *  pure functions of GetRECT(), so only the close button needs repositioning.
   *  N.B. the bounds are written straight to mRECT, never through SetRECT(): iPlug2's
   *  SetRECT() calls OnResize(), so going through it here would recurse into this
   *  function forever and exhaust the stack. */
  void OnResize() override
  {
    IGraphics* pUI = GetUI();
    if (pUI != nullptr)
      mRECT = IRECT(0.0f, 0.0f, static_cast<float>(pUI->Width()), static_cast<float>(pUI->Height()));

    if (IControl* closeButton = GetNamedChild("Close"))
      closeButton->SetRECT(CornerButtonArea(GetRECT()));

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
        || mState->tonesInFlight.load() > 0
        || mState->modelsInFlight.load() > 0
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
      // had triggered a search. fetchPage(false) resets the list and any post.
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
    drawFolderSelector(g, folderArea());

    const auto list = listArea();
    // DroidSans-Bold for the result name: the same Roboto/Droid family reads bolder than
    // Roboto-Regular without mixing two typefaces in one row.
    const IText rowTitle(14.0f, COLOR_WHITE, "DroidSans-Bold", EAlign::Near, EVAlign::Middle);

    // Draw the tone rows in the scroll window. An expanded post shows its models as a
    // collapsing tray of smaller rows directly below its row.
    const int rows = visibleRowCount();
    for (int i = mScrollRow; i < mScrollRow + rows && i < static_cast<int>(mTones.size()); ++i)
    {
      const auto& tone = mTones[static_cast<size_t>(i)];
      const auto row = rowArea(i);
      const bool isExpanded = i == mExpanded;
      // ARGB again: these are opaque dark fills, so the theme accent marks the open
      // post instead of tinting its background.
      g.FillRect(IColor(255, 35, 35, isExpanded ? 55 : 42), row);
      if (isExpanded)
        g.DrawRect(accent().WithOpacity(0.85f), row, nullptr, 2.0f);
      g.DrawText(rowTitle, tone.title.c_str(), row.GetPadded(-8.0f).GetFromTop(14.0f));

      // Subtitle drawn as runs so the model count can be bold while the rest stays
      // regular. Each run is measured and laid out left-to-right on one baseline.
      const std::string gear = tone.gear.empty() ? "Unknown gear" : tone.gear;
      std::vector<std::pair<std::string, bool>> runs;
      if (isExpanded)
      {
        runs.emplace_back(gear + " | ", false);
        runs.emplace_back(std::to_string(static_cast<int>(mCachedModels.size())) + " models", true);
        runs.emplace_back(" | click to collapse", false);
      }
      else
      {
        runs.emplace_back(gear + " | " + std::to_string(tone.downloads) + " downloads", false);
        if (tone.modelsCount > 0)
        {
          runs.emplace_back(" | ", false);
          runs.emplace_back(std::to_string(tone.modelsCount) + " models", true);
        }
        runs.emplace_back(" | click to expand", false);
      }
      drawRuns(g, runs, row.GetPadded(-8.0f).GetFromBottom(12.0f));
    }

    // The tray: as many model rows as fit under the expanded post. Styled with the
    // plug-in's own palette — a recessed dark panel, a theme-coloured accent bar on
    // its left edge and hairline separators — so the sub-results read as part of the
    // plugin instead of a foreign widget. (Opacity goes through WithOpacity(): the
    // 4-argument IColor constructor is ARGB, so a small last argument means opaque.)
    if (mExpanded >= 0 && mExpanded < static_cast<int>(mTones.size()))
    {
      const auto tray = trayArea();
      // Fully opaque, using the plugin's own base black: the tray is a solid panel
      // sitting on the plug-in's background, not a translucent wash over the rows.
      g.FillRect(PluginColors::NAM_1, tray);
      g.FillRect(accent().WithOpacity(0.55f), IRECT(tray.L, tray.T, tray.L + 2.0f, tray.B));

      const IText modelName(12.0f, PluginColors::HELP_TEXT, "Roboto-Regular", EAlign::Near, EVAlign::Middle);
      const IText modelHint(10.0f, PluginColors::HELP_TEXT.WithOpacity(0.5f), "Roboto-Regular",
                            EAlign::Far, EVAlign::Middle);
      const int modelRows = visibleModelRows();
      for (int m = mModelScroll; m < static_cast<int>(mCachedModels.size()) && m < mModelScroll + modelRows; ++m)
      {
        const auto& model = mCachedModels[static_cast<size_t>(m)];
        const auto modelRow = modelRowArea(m);
        // Separator under every row except the last visible one, so the list reads
        // as a stack of items rather than one filled block.
        if (m < mModelScroll + modelRows - 1)
          g.DrawRect(COLOR_WHITE.WithOpacity(0.07f), IRECT(modelRow.L, modelRow.B, modelRow.R, modelRow.B + 1.0f), nullptr, 1.0f);
        const auto textArea = modelRow.GetPadded(-8.0f);
        g.DrawText(modelName, model.name.c_str(), textArea);
        g.DrawText(modelHint, "click to download", textArea);
      }

      if (static_cast<int>(mCachedModels.size()) == 0)
      {
        const IText trayHint(11.0f, PluginColors::HELP_TEXT.WithOpacity(0.5f), "Roboto-Regular",
                             EAlign::Near, EVAlign::Middle);
        g.DrawText(trayHint, mCachedModelsForToneId >= 0 ? "No models in this post" : "Loading models...", tray);
      }
      else if (maxModelScrollRow() > 0)
        drawTrayIndicator(g, tray);
    }

    if (mTones.empty())
    {
      const IText hint(13.0f, COLOR_WHITE, "Roboto-Regular", EAlign::Center, EVAlign::Middle);
      g.DrawText(hint, "Type a search query above and press Enter", list);
    }
    else if (maxScrollRow() > 0)
      drawScrollIndicator(g, list);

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

    // Download-folder selector: open the folder menu. The pick is handled in
    // OnPopupMenuSelection, which also persists the choice through the plug-in.
    if (folderArea().Contains(x, y))
    {
      refreshDownloadFolder();
      showFolderMenu();
      return;
    }

    // Expanded post: its model tray is clicked to download a specific model.
    if (mExpanded >= 0 && mExpanded < static_cast<int>(mTones.size()))
    {
      const int modelRows = visibleModelRows();
      for (int m = mModelScroll; m < static_cast<int>(mCachedModels.size()) && m < mModelScroll + modelRows; ++m)
      {
        if (modelRowArea(m).Contains(x, y))
        {
          startModelDownload(mCachedModels[static_cast<size_t>(m)]);
          return;
        }
      }
    }

    // Any tone row toggles its post (expanding fetches its models; collapsing just
    // closes the tray). The tone's own download is reached from its model tray.
    for (int i = mScrollRow; i < mScrollRow + visibleRowCount() && i < static_cast<int>(mTones.size()); ++i)
    {
      if (rowArea(i).Contains(x, y))
      {
        toggleExpand(i);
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
  // Popup-menu tags for the download-folder selector. Library-folder options use
  // kFolderLibTag + index; the default and "new folder" actions use their own tags.
  enum : int { kFolderDefaultTag = -100, kFolderNewTag = -200, kFolderLibTag = 0 };
  static constexpr float kRowHeight = 42.0f;
  static constexpr float kRowStep = 48.0f;
  static constexpr float kModelHeight = 34.0f;
  static constexpr float kModelStep = 38.0f;
  // How far the expanded post's model tray is inset from the tone rows, so the
  // sub-results read as nested inside the post that opened them.
  static constexpr float kTrayIndent = 12.0f;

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
    bool hasModels = false;
    std::vector<tone3000::ModelItem> models; // one page of an expanded post's models
    bool appendModels = false;               // merge into the post's model buffer
    int modelPage = 0;                       // page number the published models came from
    int modelTotalCount = 0;                 // server-side total for that post
    int expandedToneId = -1;                 // which post these models belong to
    // Model fetches are guarded by their own generation, so expanding a post does not
    // cancel an in-flight tone search (and vice versa).
    int modelGeneration = 0;
    std::string downloadedPath;
    // In-flight counters, one per kind of fetch. They do two jobs: IsDirty() keeps the
    // panel redrawing (and pollResults() running) until every worker reports back, and
    // the paging helpers refuse to launch a second page while one is still in flight.
    // Only workers touch them, so a UI-thread flag cannot be cleared early.
    std::atomic<int> tonesInFlight{0};
    std::atomic<int> modelsInFlight{0};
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
  /** The download-folder selector bar: a strip under the API/search bars showing the
   *  chosen folder and a dropdown arrow. Clicking it opens the folder menu. */
  IRECT folderArea() const
  {
    // Sits just below the API/search bars (which occupy 45..81 of the content area),
    // with a small gap, and is ~28px tall.
    const auto bar = topBarArea();
    return IRECT(bar.L, bar.B + 6.0f, bar.R, bar.B + 6.0f + 28.0f);
  }
  // The list starts below the folder selector, so it shrinks by the selector's height.
  IRECT listArea() const { return contentArea().GetReducedFromTop(127.0f).GetReducedFromBottom(34.0f); }
  IRECT statusArea() const { return contentArea().GetFromBottom(26.0f); }

  /** Screen rect of tone row @p index inside the scroll window. */
  IRECT rowArea(int index) const
  {
    const auto list = listArea();
    const int top = list.T + (index - mScrollRow) * kRowStep;
    return IRECT(list.L, top, list.R, top + kRowHeight);
  }
  int visibleRowCount() const { return static_cast<int>(listArea().H() / kRowStep); }

  int modelCount() const
  {
    return mExpanded >= 0 && mExpanded < static_cast<int>(mTones.size())
             ? static_cast<int>(mCachedModels.size()) : 0;
  }

  /** Height left under the open post for its models. */
  float traySpace() const
  {
    if (mExpanded < 0 || mExpanded >= static_cast<int>(mTones.size()))
      return 0.0f;
    return std::max(0.0f, listArea().B - rowArea(mExpanded).B);
  }

  /** How many model rows the tray shows at once. */
  int visibleModelRows() const
  {
    return static_cast<int>(traySpace() / kModelStep);
  }

  /** Last model row the tray's own scroll window can sit on. */
  int maxModelScrollRow() const
  {
    return std::max(0, modelCount() - visibleModelRows());
  }

  /** Move the tray's scroll window, clamped to the loaded models. Reaching its end
   *  pulls the post's next page. */
  bool scrollToModel(int row)
  {
    if (mCachedModels.empty())
      return false;
    const int clamped = std::clamp(row, 0, maxModelScrollRow());
    if (clamped == mModelScroll)
      return false;
    mModelScroll = clamped;
    SetDirty(true);
    maybeLoadMoreModels();
    return true;
  }

  /** The tray panel: an opaque, inset block hugging the post's models, from the
   *  post's bottom edge down to the last loaded model (or the bottom of the list
   *  when the post has more models than fit). Inset so it reads as nested inside
   *  the post that opened it. */
  IRECT trayArea() const
  {
    if (mExpanded < 0 || mExpanded >= static_cast<int>(mTones.size()))
      return IRECT();
    const auto list = listArea();
    const float top = rowArea(mExpanded).B;
    const float wanted = std::max(kModelStep, static_cast<float>(mCachedModels.size()) * kModelStep);
    return IRECT(list.L + kTrayIndent, top, list.R, top + std::min(traySpace(), wanted));
  }

  /** Whether a point lies inside the tray's own viewport, i.e. in the post's model
   *  list rather than in the whole list. */
  bool trayContains(float y) const
  {
    const auto tray = trayArea();
    return tray.H() > 0.0f && y >= tray.T && y <= tray.B;
  }

  /** Screen rect of model row @p index inside the expanded post. Uses the tray's
   *  geometry so the click test and the drawing agree. */
  IRECT modelRowArea(int index) const
  {
    const auto tray = trayArea();
    const auto top = tray.T + (index - mModelScroll) * kModelStep;
    return IRECT(tray.L, top, tray.R, top + kModelHeight);
  }

  /** Rows the whole list occupies: one per tone plus the visible models of the
   *  expanded post. The scroll window's floor is this minus the viewport. */
  int totalRowCount() const
  {
    return static_cast<int>(mTones.size()) + visibleModelRows();
  }

  /** Last row the scroll window can sit on without showing an empty row below it. */
  int maxScrollRow() const
  {
    return std::max(0, totalRowCount() - visibleRowCount());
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

  /** The plug-in's own accent colour. Taking it from the plugin (rather than the
   *  static PluginColors constant) keeps the browser on the same theme as the knobs,
   *  which the plugin can retint at runtime. */
  IColor accent() { return PLUG()->GetThemeColor(); }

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

  /** The download-folder selector bar: the chosen folder's name on the left and a
   *  dropdown arrow on the right, so it reads as a menu trigger. Clicking it opens the
   *  folder menu (handled in OnMouseDown). Styled like the input bars so it sits on the
   *  same panel. */
  void drawFolderSelector(IGraphics& g, const IRECT& area)
  {
    g.FillRect(IColor(255, 35, 35, 42), area);
    g.DrawRect(PluginColors::NAM_THEMECOLOR, area, nullptr, 2.0f);
    const auto inner = area.GetPadded(-8.0f);
    const IText labelText(12.0f, COLOR_WHITE, "Roboto-Regular", EAlign::Near, EVAlign::Middle);
    const IText hint(10.0f, COLOR_WHITE.WithOpacity(0.5f), "Roboto-Regular", EAlign::Far, EVAlign::Middle);
    g.DrawText(labelText, ("Download folder: " + downloadFolderLabel()).c_str(), inner);
    g.DrawText(hint, "click to change", inner);
  }

  /** Draw a line of text as a sequence of runs, each either regular (Roboto) or bold
   *  (DroidSans-Bold), laid out left-to-right on one baseline. Each run's width is
   *  measured so the next run starts right where the previous ends — this lets a single
   *  line mix weights (e.g. a bold model count inside a regular subtitle). */
  void drawRuns(IGraphics& g, const std::vector<std::pair<std::string, bool>>& runs, const IRECT& area)
  {
    const IText regular(11.0f, COLOR_WHITE, "Roboto-Regular", EAlign::Near, EVAlign::Middle);
    const IText bold(11.0f, COLOR_WHITE, "DroidSans-Bold", EAlign::Near, EVAlign::Middle);

    float x = area.L;
    for (const auto& run : runs)
    {
      const IText& font = run.second ? bold : regular;
      IRECT bounds;
      const float w = g.MeasureText(font, run.first.c_str(), bounds);
      g.DrawText(font, run.first.c_str(), IRECT(x, area.T, x + w, area.B));
      x += w;
    }
  }

  /** Thin position indicator on the right edge of the list, drawn only when the
   *  scroll window can actually move, so scrolling reads as visible. */
  // Not const: it reads the plugin's accent through GetDelegate(), which iPlug2 does
  // not mark const.
  void drawScrollIndicator(IGraphics& g, const IRECT& list)
  {
    const int maxScroll = maxScrollRow();
    if (maxScroll <= 0)
      return;

    // N.B. IColor is ARGB: an opacity has to go through WithOpacity(), never the
    // alpha slot of the 4-argument constructor.
    const auto track = IRECT(list.R - 5.0f, list.T, list.R, list.B);
    g.FillRect(COLOR_WHITE.WithOpacity(0.12f), track);

    const int totalRows = totalRowCount();
    const float thumbHeight = std::max(16.0f, track.H() * static_cast<float>(visibleRowCount()) / static_cast<float>(totalRows));
    const float top = track.T + (track.H() - thumbHeight) * static_cast<float>(mScrollRow) / static_cast<float>(maxScroll);
    g.FillRect(accent().WithOpacity(0.7f), IRECT(track.L, top, track.R, top + thumbHeight));
  }

  /** The tray's own position indicator, on its right edge, drawn only when the tray
   *  has more models than it shows — so its scrolling is visible as such. */
  void drawTrayIndicator(IGraphics& g, const IRECT& tray)
  {
    const int maxScroll = maxModelScrollRow();
    if (maxScroll <= 0)
      return;

    const auto track = IRECT(tray.R - 4.0f, tray.T, tray.R, tray.B);
    g.FillRect(COLOR_WHITE.WithOpacity(0.12f), track);

    const float thumbHeight = std::max(12.0f, track.H() * static_cast<float>(visibleModelRows()) / static_cast<float>(modelCount()));
    const float top = track.T + (track.H() - thumbHeight) * static_cast<float>(mModelScroll) / static_cast<float>(maxScroll);
    g.FillRect(accent().WithOpacity(0.7f), IRECT(track.L, top, track.R, top + thumbHeight));
  }

  /** Status line plus where the scroll window sits, so the paging behaviour is
   *  visible rather than implied. */
  std::string statusLine() const
  {
    if (mTones.empty())
      return mStatus;

    const int totalRows = totalRowCount();
    const int maxScroll = maxScrollRow();
    WDL_String line;
    line.SetFormatted(256, "%s | rows %d-%d of %d%s", mStatus.c_str(), mScrollRow + 1,
                      std::min(mScrollRow + visibleRowCount(), totalRows), totalRows,
                      maxScroll > 0 ? " | scroll for more" : "");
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

    // Update the visible state on the UI thread right away. A fresh list must not
    // keep the previous query's rows on screen, and its scroll window starts at the
    // top; any expanded post belongs to the old list and collapses with it.
    if (!append)
    {
      mTones.clear();
      mTotalCount = 0;
      mScrollRow = 0;
      mLoadedPage = 0;
      mReachedEnd = false;
      mExpanded = -1;
      mModelScroll = 0;
      mCachedModels.clear();
      mCachedModelsForToneId = -1;
      mLoadedModelPage = 0;
      mTotalModelCount = 0;
      mReachedModelEnd = false;
    }
    mStatus = status;
    SetDirty(true);

    if (!canFetch)
      return;

    state->tonesInFlight.fetch_add(1); // keeps the panel dirty until the worker reports back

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
      state->resultVersion.fetch_add(1); // signal "a fetch finished" even if it was superseded
      state->tonesInFlight.fetch_sub(1);
    }).detach();
  }

  /** Pull the next page when the scroll window reaches the end of the loaded buffer.
   *  The in-flight counter refuses a second page while one is still running, so a fast
   *  scroll cannot fan out requests. */
  void maybeLoadMore()
  {
    if (mState->tonesInFlight.load() > 0 || mReachedEnd || mApiKey.empty() || mSearchQuery.empty())
      return;
    if (mScrollRow + visibleRowCount() < static_cast<int>(mTones.size()))
      return; // rows left to show from what is already loaded
    if (mTotalCount > 0 && static_cast<int>(mTones.size()) >= mTotalCount)
      return; // every match is already loaded
    fetchPage(mSearchQuery, mLoadedPage + 1, true);
  }

  /** Expand/collapse the post at @p index. Expanding fetches its models in the
   *  background (a small request, cached per post); collapsing only resets the view. */
  void toggleExpand(int index)
  {
    if (index == mExpanded)
    {
      mExpanded = -1;
      mModelScroll = 0;
      SetDirty(true);
      return;
    }

    const auto& tone = mTones[static_cast<size_t>(index)];
    mExpanded = index;
    mModelScroll = 0;
    SetDirty(true);

    if (mCachedModelsForToneId == tone.id)
    {
      // Models were fetched for this post before: show them straight from the cache
      // instead of re-requesting them. Pull any page the cache never reached.
      mStatus = std::to_string(mCachedModels.size()) + " models for \"" + tone.title + "\"";
      SetDirty(true);
      maybeLoadMoreModels();
      return;
    }

    // A different post: drop the previous post's models and its paging state, so the
    // tray shows its own loading state rather than another post's rows.
    mCachedModels.clear();
    mCachedModelsForToneId = -1;
    mTotalModelCount = 0;
    mLoadedModelPage = 0;
    mReachedModelEnd = false;
    fetchModelsPage(index, 1, false);
  }

  /** Pull the next page of the open post's models when its tray scroll reaches the
   *  end of the loaded models. Same rule as the whole list: one page in flight. */
  void maybeLoadMoreModels()
  {
    if (mState->modelsInFlight.load() > 0 || mReachedModelEnd || mExpanded < 0 || mApiKey.empty())
      return;
    if (mModelScroll + visibleModelRows() < static_cast<int>(mCachedModels.size()))
      return; // models left to show from what is already loaded
    if (mTotalModelCount > 0 && static_cast<int>(mCachedModels.size()) >= mTotalModelCount)
      return; // every model of the post is already loaded
    fetchModelsPage(mExpanded, mLoadedModelPage + 1, true);
  }

  /** Fetch one page of the post at @p index on a worker, replacing or appending to the
   *  post's model buffer. Guarded by the model generation, which is separate from the
   *  tone search's, so the two never cancel each other. */
  void fetchModelsPage(int index, int page, bool append)
  {
    if (index < 0 || index >= static_cast<int>(mTones.size()))
      return;
    const auto& tone = mTones[static_cast<size_t>(index)];
    auto state = mState;
    int generation = 0;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      generation = ++state->modelGeneration;
      state->hasModels = false;
      state->models.clear();
      state->appendModels = append;
      state->modelPage = page;
      state->expandedToneId = tone.id;
      state->status = append ? std::string("Loading more models...")
                             : std::string("Loading models for \"") + tone.title + "\"...";
    }

    mStatus = state->status;
    SetDirty(true);

    state->modelsInFlight.fetch_add(1);
    tone3000::Tone3000Client client = mClient;
    std::thread([state, client, tone, page, append, generation]() mutable {
      std::string error;
      auto result = client.modelsForTone(tone.id, page, error);
      std::lock_guard<std::mutex> lock(state->mutex);
      if (generation == state->modelGeneration)
      {
        state->hasModels = error.empty();
        if (state->hasModels)
        {
          state->models = result.models;
          if (result.totalCount > 0)
            state->modelTotalCount = result.totalCount;
          const int known = result.totalCount > 0 ? result.totalCount : static_cast<int>(result.models.size());
          state->status = append
                            ? (result.models.empty() ? std::string("No more models to load")
                                                    : std::to_string(result.models.size()) + " more models loaded")
                            : std::to_string(known) + " models for \"" + tone.title + "\"";
        }
        else
          state->status = error;
      }
      state->resultVersion.fetch_add(1);
      state->modelsInFlight.fetch_sub(1);
    }).detach();
  }

  /** Download one specific model of the expanded post. The destination folder is the
   *  user's chosen download folder (or the plug-in's default), read on the UI thread
   *  before the worker launches so the worker never touches the control. */
  void startModelDownload(const tone3000::ModelItem& model)
  {
    auto state = mState;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->downloadBusy)
        return; // one download at a time; the panel closes after a success
      state->downloadBusy = true;
      state->status = "Downloading \"" + model.name + "\"...";
    }

    tone3000::Tone3000Client client = mClient;
    // Capture the destination directory now (UI thread); the worker only gets a string.
    const std::string destinationDir = downloadDirectory();
    std::thread([state, client, model, destinationDir]() mutable {
      std::string error;
      std::string fileName = tone3000::Tone3000Client::sanitizeFileName(model.name);
      if (fileName.size() < 4 || fileName.compare(fileName.size() - 4, 4, ".nam") != 0)
        fileName += ".nam";
      const std::string destination = destinationDir + "/" + fileName;

      const bool ok = client.downloadModel(model.url, destination, error);
      std::lock_guard<std::mutex> lock(state->mutex);
      state->downloadBusy = false;
      if (ok)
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
      // A fresh list invalidates any expanded post and its cached models: the post
      // may not exist in the new buffer, and stale models would show under a row
      // that is no longer that tone.
      mExpanded = -1;
      mModelScroll = 0;
      mCachedModels.clear();
      mCachedModelsForToneId = -1;
      mLoadedModelPage = 0;
      mTotalModelCount = 0;
      mReachedModelEnd = false;
      listApplied = true;
    }
    if (state->hasModels)
    {
      state->hasModels = false;
      // Only the post that is open now may take these models: a superseded page, or a
      // page for a post the user has since collapsed, is dropped.
      if (mExpanded >= 0 && state->expandedToneId == mTones[static_cast<size_t>(mExpanded)].id)
      {
        const bool append = state->appendModels;
        if (append)
          mCachedModels.insert(mCachedModels.end(), state->models.begin(), state->models.end());
        else
        {
          mCachedModels = state->models;
          mModelScroll = 0; // a fresh page starts the tray's window at its top
        }
        if (append && state->models.empty())
          mReachedModelEnd = true; // the API has nothing past what is loaded
        if (state->modelTotalCount > 0)
          mTotalModelCount = state->modelTotalCount;
        mLoadedModelPage = state->modelPage;
        mCachedModelsForToneId = state->expandedToneId;
        // When the tray already shows every loaded model, its scroll cannot fire, so
        // the post's remaining pages are pulled here instead — otherwise a tall panel
        // would never reach models past the first page.
        maybeLoadMoreModels();
      }
      listApplied = true;
    }
    mAppliedResultVersion = state->resultVersion.load(); // mark everything published as applied
    if (statusChanged || listApplied)
      SetDirty(true); // one-shot redraw; a stale flag would spin the UI at 60 fps
  }

  // --- download-folder selection ---

  /** Pull the plug-in's persisted choice into the page's cache. Called on construction and
   *  whenever the page opens, so the tray and the download worker always see the current
   *  folder the user picked. */
  void refreshDownloadFolder()
  {
    if (mGetDownloadFolder)
      mDownloadFolder = mGetDownloadFolder();
  }

  /** Label shown on the folder selector: the chosen folder's name, or the default path when
   *  no choice has been made. Shortened so the bar reads on one line. */
  std::string downloadFolderLabel() const
  {
    if (mDownloadFolder.empty())
      return "Default: ~/Documents/Tone3000/Models";
    // Show the folder's own name (last path component), not the whole path.
    const auto slash = mDownloadFolder.find_last_of('/');
    return slash == std::string::npos ? mDownloadFolder : mDownloadFolder.substr(slash + 1);
  }

  /** The directory a model download lands in: the chosen folder if one is set, otherwise
   *  the plug-in's default ~/Documents/Tone3000/Models. */
  std::string downloadDirectory() const
  {
    return mDownloadFolder.empty() ? modelDirectory() : mDownloadFolder;
  }

  /** Build and open the folder selector's popup menu: the default, every library folder,
   *  and "Choose a new folder…". The chosen folder is marked so the current pick reads
   *  back as such. */
  void showFolderMenu()
  {
    mFolderMenu.Clear();

    const auto folders = mGetFolders ? mGetFolders() : std::vector<NAMLibraryFolderEntry>{};

    // Default option: tag -100, checked when no folder has been chosen.
    mFolderMenu.AddItem(new IPopupMenu::Item(
        "Default (~/Documents/Tone3000/Models)",
        mDownloadFolder.empty() ? IPopupMenu::Item::kChecked : IPopupMenu::Item::kNoFlags,
        kFolderDefaultTag));

    // One option per library folder. The chosen one is checked.
    for (int i = 0; i < static_cast<int>(folders.size()); ++i)
    {
      const auto& f = folders[static_cast<size_t>(i)];
      const bool isChosen = f.path == mDownloadFolder;
      mFolderMenu.AddItem(new IPopupMenu::Item(
          f.label.c_str(),
          isChosen ? IPopupMenu::Item::kChecked : IPopupMenu::Item::kNoFlags,
          kFolderLibTag + i));
    }

    mFolderMenu.AddItem(new IPopupMenu::Item("Choose a new folder...", IPopupMenu::Item::kNoFlags, kFolderNewTag));

    GetUI()->CreatePopupMenu(*this, mFolderMenu, folderArea(), kNoValIdx);
  }

  /** Handle a pick from the folder menu. */
  void OnPopupMenuSelection(IPopupMenu* pSelectedMenu, int valIdx) override
  {
    if (pSelectedMenu != &mFolderMenu)
    {
      IContainerBase::OnPopupMenuSelection(pSelectedMenu, valIdx);
      return;
    }

    IPopupMenu::Item* pItem = pSelectedMenu->GetChosenItem();
    if (pItem == nullptr)
      return;

    const int tag = pItem->GetTag();
    if (tag == kFolderDefaultTag)
    {
      // Back to the plug-in's default folder.
      if (mSetDownloadFolder)
        mSetDownloadFolder("");
      refreshDownloadFolder();
      SetDirty(true);
      return;
    }

    if (tag == kFolderNewTag)
    {
      // Prompt for a directory, add it to the library, and make it the download folder.
      WDL_String startDir;
      auto setFn = mSetDownloadFolder;
      auto getFolders = mGetFolders;
      GetUI()->PromptForDirectory(startDir, [this, setFn, getFolders](const WDL_String& fileName, const WDL_String& path) {
        if (path.GetLength())
        {
          const std::string p = path.Get();
          if (setFn)
            setFn(p);
          refreshDownloadFolder();
          SetDirty(true);
        }
      });
      return;
    }

    // A library folder: tags kFolderLibTag + index.
    const int idx = tag - kFolderLibTag;
    const auto folders = mGetFolders ? mGetFolders() : std::vector<NAMLibraryFolderEntry>{};
    if (idx >= 0 && idx < static_cast<int>(folders.size()))
    {
      if (mSetDownloadFolder)
        mSetDownloadFolder(folders[static_cast<size_t>(idx)].path);
      refreshDownloadFolder();
      SetDirty(true);
    }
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
  bool mReachedEnd = false;  // the API reported nothing past the loaded buffer
  int mExpanded = -1;        // list index whose model tray is open, or -1
  int mModelScroll = 0;      // first model row shown inside the tray
  std::vector<tone3000::ModelItem> mCachedModels; // every page of the expanded post, in order
  int mCachedModelsForToneId = -1;                // which tone the cache holds
  int mLoadedModelPage = 0;      // last API page merged into the post's model buffer
  int mTotalModelCount = 0;      // server-side model count for the expanded post
  bool mReachedModelEnd = false; // the API reported nothing past the loaded models
  std::string mStatus = "Type a search query and press Enter";
  bool mWillHide = false;
  int mTextEntryTarget = kTextEntryNone; // which bar owns the open text entry (UI thread only)
  int mAppliedResultVersion = 0; // last resultVersion seen by pollResults (UI thread only)
  std::shared_ptr<JobState> mState = std::make_shared<JobState>();

  // --- download-folder selection ---
  // The plug-in owns the persistent choice (global JSON, shared across instances). The page
  // caches it here so the download worker can read it on the UI thread before launching.
  std::function<std::vector<NAMLibraryFolderEntry>()> mGetFolders;
  std::function<std::string()> mGetDownloadFolder;
  std::function<void(const std::string&)> mSetDownloadFolder;
  std::string mDownloadFolder; // cached copy of the plug-in's choice ("" = default)
  IPopupMenu mFolderMenu {"Download folder"};
};