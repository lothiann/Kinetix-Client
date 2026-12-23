// (c) Kinetix. ClickGUI overlay component.
// v1.56.39: Full UX (drag, toggle, slider, expand/collapse) + 30% background
// dimming with smooth animation. Row states are reference-only (no real
// behavior wired to game systems) — will be replaced with real hooks later.
//
// Layout pipeline:
//   data model (mirrors upload/clickgui.html `data` object, mutable)
//     -> Yoga tree built per panel each frame
//       -> YGNodeCalculateLayout
//         -> rectangles read back and drawn via IGraphics.
//
// UX:
//   - Drag panel by header (left mouse). Z-order: dragged panel on top.
//   - Click ✓ / name → toggle on/off.
//   - Click ▶/▼ → expand/collapse children (expandable rows).
//   - Click ▼ in header → collapse column body.
//   - Drag slider thumb → change value.
//   - Dropdown / Input: visual only this iteration (rendered, not interactive).
//
// Animation:
//   - Open/close: panels fly in from random offscreen positions,
//     cubic-bezier(0.16, 1, 0.3, 1) easing, 0.55s.
//   - Background dimming: 0% → 30% black overlay, same easing curve.

#ifndef GAME_CLIENT_COMPONENTS_KINETIX_CLICKGUI_CLICKGUI_H
#define GAME_CLIENT_COMPONENTS_KINETIX_CLICKGUI_CLICKGUI_H

#include <base/color.h>
#include <base/vmath.h>

#include <cstdint>
#include <string>
#include <vector>

#include <yoga/Yoga.h>

#include <engine/client/enums.h> // MAX_DUMMIES (v1.56.282: Dummy Manager per-dummy state)

#include <game/client/component.h>
#include <engine/graphics.h> // IGraphics::CFrameBufferHandle (v1.56.287: BG Blur)

class CClickGui : public CComponent
{
public:
        CClickGui() = default;
        ~CClickGui() override = default;

        int Sizeof() const override { return sizeof(*this); }

        void OnInit() override;
        void OnReset() override;
        void OnShutdown() override { DestroyBlurFbos(); }
        void OnWindowResize() override { DestroyBlurFbos(); }
        void OnRender() override;
        bool OnInput(const IInput::CEvent &Event) override;
        bool OnCursorMove(float x, float y, IInput::ECursorType CursorType) override;
        bool OnTouchState(std::vector<IInput::CTouchFingerState> &vTouchFingerStates) override;

        bool PerformanceTestRunning() const;
        bool RenderTestRunning() const;
        void RecordPredictionMeasurement(int64_t DurationNs);
        void RecordPredictionUsage(const char *pCategory, int64_t DurationNs);
        void RecordRenderUsage(const char *pCategory, int64_t DurationNs);
        void RecordRenderFrame(float FrameTime);

        static constexpr int NUM_PANELS = 11; // v1.56.286: + Search (last panel)

        // v6.15: state of one ArrayList editor button (Editor / Game Editor /
        // ClickGUI Editor) for the given section row ("ArrayList", "ArrayInfo",
        // "ArrayPlayer", "ArrayAgent"). Fills the editor-active flag (label and
        // color) and whether the Reset half is visible (position modified).
        void ArrayEditorChildState(const char *pSection, const char *pContainerName, bool &EditorActive, bool &ResetVisible);

        // v6.18: .map Exploit (Functions -> Exploits). ClickGUI-local state only.
        void OpenMapExploitPicker();
        void OnMapExploitPicked(const char *pPath);
        void MapExploitUnpick();
        void MapExploitInject();


private:
        // Animation state: 0.0 = fully closed, 1.0 = fully open.
        float m_AnimProgress = 0.0f;

        // v1.56.77: dynamic ClickGUI accent color (replaces hardcoded 0xff9d4edd).
        // Mutable so the user can change it via the HEX input in Settings.
        // m_AccentColorRGBA = packed 0xAARRGGBB. Default = vivid purple.
        unsigned m_AccentColorRGBA = 0xff9d4edd;
        // Rainbow mode: when enabled, m_AccentColorRGBA is overwritten each frame
        // with a hue-rotating color. m_RainbowHue = 0..360 degrees.
        bool m_RainbowEnabled = false;
        float m_RainbowHue = 0.0f;
        float m_RainbowSpeed = 1.0f; // hue degrees per second
        // v1.56.78: saved accent color before rainbow was enabled. Restored when
        // rainbow is disabled so the manual HEX color comes back.
        unsigned m_SavedAccentColorRGBA = 0xff9d4edd;

        // v1.56.199: configurable panel background color (replaces hardcoded COL_PANEL_BG).
        // Packed 0xAARRGGBB. Default = dark navy 0xff161622.
        unsigned m_PanelBgRGBA = 0xff161622;
        // Opacity of the accent / panel colors (0..1), multiplied at draw time.
        float m_MainOpacity = 1.0f;
        float m_PanelOpacity = 1.0f;
        // v1.56.199: configurable background blackout percentage (0-100).
        // Replaces hardcoded BG_DIM_ALPHA. Stored as integer percent; divided by 100
        // at render time. Default = 30 (30%).
        int m_BgBlackout = 30;

        // Per-panel offscreen target (randomized each time ClickGUI closes).
        vec2 m_aOffscreenPos[NUM_PANELS] = {};
        bool m_aOffscreenValid[NUM_PANELS] = {};

        // Track cl_clickgui state to detect transitions (for picking fresh offscreen spots).
        bool m_WasOpen = false;

        // Per-panel current position (draggable). Initialized to home on first open.
        vec2 m_aPanelPos[NUM_PANELS] = {};
        bool m_aPanelPosValid[NUM_PANELS] = {};

        // Per-panel collapsed state (body hidden, only header shown).
        bool m_aPanelCollapsed[NUM_PANELS] = {};

        // Z-order: which panel is on top (0..2, higher = on top). Dragged panel
        // gets bumped to top. We render in low->high order so high paints last.
        int m_aZOrder[NUM_PANELS] = {};

        // v1.56.175: Drag-to-sort order. m_aPanelOrder[slot] = panelIdx occupying
        // that slot. Default identity {0,1,2,3,4,5}. Dragging a panel over another
        // panel's slot swaps them in this array; the swapped-out panel glides to
        // the dragged panel's old slot. Slot positions come from SlotHomePos().
        int m_aPanelOrder[NUM_PANELS] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10};

        // v1.56.176: per-panel current rendered height (HEADER_HEIGHT + visible body).
        // Updated each frame in RenderPanel. Used by SlotHomePos to stack the Info
        // panel (slot 5) directly under the panel in slot 4 with FLOW_GAP spacing.
        // Has a 1-frame lag (read previous frame's height) — invisible at 60fps.
        float m_aPanelCurrentHeight[NUM_PANELS] = {};
        // Vertical gap between stacked panels (slot 4 -> slot 5) in flow layout.
        static constexpr float FLOW_GAP = 12.0f;

        // v1.56.176: rolling average FPS for the Info panel. Updated each frame
        // via exponential moving average (EMA). Displayed as "AVG FPS: <n>".
        float m_AvgFps = 0.0f;

        // Drag state.
        bool m_Dragging = false;
        int m_DragPanelIdx = -1; // which panel is being dragged
        vec2 m_DragOffset = vec2(0, 0); // mouse - panel-topleft at drag start
	void *m_pSortRows = nullptr;
	int m_SortRowCount = 0;
	int m_SortDragId = -1;
	int m_SortPanel = -1;
	int m_SortParent = -1;
	void UpdateFunRows();
	void UpdateSortableDrag();

        // Slider drag state.
        int m_DragSliderPanel = -1;
        int m_DragSliderRow = -1;
        int m_DragSliderChild = -1; // -1 = top-level row, >=0 = child index within expandable
        // v6.17: second nesting level — a slider inside a Custom row resolves
        // to (Child = the Custom row, SubChild = its zone child). The zone rect
        // is recomputed from these indices exactly like the expandable-child
        // case recomputes its own rect. -1 = not a Custom zone.
        int m_DragSliderSubChild = -1;
        // v6.16: Shift fine-drag anchor — the drag is relative from this point
        // (re-based every frame in normal mode, frozen while Shift is held:
        // the value then follows the mouse at 1/3 speed without thumb jumps).
        float m_DragSliderAnchorX = 0.0f;
        float m_DragSliderAnchorVal = 0.0f;
        bool m_DragSliderShiftHeld = false;
        bool m_DragRangeUpper = false;

        // v1.56.284: panel edge resize (Dynamic scale). Dragging the right /
        // bottom edge of a panel live-updates KxPanelsWidth / KxPanelsHeight.
        int m_ResizePanel = -1;
        int m_ResizeEdge = 0; // 1 = right edge (width), 2 = bottom edge (height), 3 = corner
        vec2 m_ResizeStartMouse = vec2(0, 0);
        float m_ResizeStartW = 0.0f;
        float m_ResizeStartH = 0.0f;

        // Dropdown popup state: when open, a list of options is rendered below the
        // dropdown box. Only one dropdown can be open at a time.
        bool m_DropdownOpen = false;
        int m_DropdownPanel = -1;
        int m_DropdownRow = -1;
        int m_DropdownChild = -1;
        // v6.17: Custom-zone grandchild (dropdown inside a Custom row of an
        // expandable). -1 = the dropdown belongs to m_DropdownChild itself.
        int m_DropdownSubChild = -1;
        float m_DropdownAnim = 0.0f;

        // v6.16: Color picker popup state (opened from a Color row's swatch).
        // Only one picker popup can be open at a time. m_pColorRow is the
        // SRow* (void* — SRow is anon-namespace in the .cpp); the popup rect
        // is anchored to the swatch's bottom-right corner (m_ColorPopupX/Y).
        bool m_ColorPopupOpen = false;
        void *m_pColorRow = nullptr;
        int m_ColorPanel = -1;
        int m_ColorRowIdx = -1;
        int m_ColorChildIdx = -1;
        float m_ColorPopupX = 0.0f;
        float m_ColorPopupY = 0.0f;
        // Active drag inside the popup: 0 = none, 1 = SV square, 2 = hue strip,
        // 3 = component slider (m_ColorSliderIdx 0..3 = H/S/V/A, R/G/B/A, H/S/L/A).
        int m_ColorDragMode = 0;
        int m_ColorSliderIdx = 0;
        // Hex field editing (independent of the row Input machinery: it edits
        // m_aColorHexBuf directly and commits into the row's color on Enter).
        bool m_ColorHexEditing = false;
        char m_aColorHexBuf[16] = {};
        int m_ColorHexLen = 0;
        int m_ColorHexCursor = 0;

        // v1.56.284: ToolTip state. RenderPanel records the hovered row (if it
        // has a pToolTip); after TOOLTIP_DELAY seconds of steady hover the
        // tooltip is drawn ClickGUI-styled near the cursor. Row identity is the
        // stable pToolTip pointer (nullptr = nothing hovered this frame).
        static constexpr float TOOLTIP_DELAY = 0.45f;
        const void *m_pToolTipRow = nullptr; // hovered row this frame
        float m_ToolTipRowTime = -1.0f; // RenderFrameTime of the last hover record
        const void *m_pToolTipStable = nullptr; // row hovered continuously
        float m_ToolTipHoverSince = -1.0f; // RenderFrameTime when the hover started
        char m_aToolTipText[512] = {}; // current tooltip text

        // Input field editing state: when active, keystrokes go into the buffer.
        bool m_InputEditing = false;
        int m_InputPanel = -1;
        int m_InputRow = -1;
        int m_InputChild = -1;
        // v6.17: Custom-zone grandchild (input inside a Custom row of an
        // expandable). -1 = the input is m_InputChild itself.
        int m_InputSubChild = -1;
        // Edit buffer (static so it survives across frames; one field at a time).
        static constexpr int INPUT_BUF_SIZE = 256;
        char m_InputBuf[INPUT_BUF_SIZE] = {};
        int m_InputLen = 0;
        int m_InputCursor = 0; // cursor position (0..m_InputLen)
        int m_InputSelStart = -1; // selection start (-1 = no selection)
        int m_InputSelEnd = -1; // selection end
        // Byte offset of the fixed end; selection bounds stay sorted.
        int m_InputSelAnchor = -1;
        bool m_InputMouseSelecting = false;
        vec2 m_InputFieldPos = vec2(0.0f, 0.0f);
        vec2 m_InputFieldSize = vec2(0.0f, 0.0f);
        CScreenRect m_InputFieldClip = CScreenRect(0.0f, 0.0f, 0.0f, 0.0f);
        float m_InputTextOffsetY = 4.0f;
        // Retain the visible slice when clicking inside long text.
        float m_InputScroll = 0.0f;
        const void *m_pInputLastClickRow = nullptr;
        float m_InputLastClickTime = -100.0f;
        vec2 m_InputLastClickPos = vec2(0.0f, 0.0f);

        // Smooth drag: target position lerps to mouse, panel position lerps to target.
        vec2 m_aPanelTarget[NUM_PANELS] = {};

        // Mouse position in screen-space px (updated each frame from NativeMousePos).
        vec2 m_MousePos = vec2(0, 0);

        // v1.56.218: Android touch support. The primary finger drives m_MousePos
        // like a Windows cursor; m_vPrevTouchFingers tracks per-finger down/up
        // transitions so taps map to HandleMouseDown/Up. m_TouchActive prevents
        // OnRender from overwriting the touch position with stale NativeMousePos.
        std::vector<IInput::CTouchFingerState> m_vPrevTouchFingers;
        bool m_TouchActive = false;
        // v1.56.219: swipe-to-scroll. A fresh press is deferred (m_TouchPendingTap);
        // if the finger moves past SCROLL_STEP units the gesture becomes a scroll
        // (m_TouchScrollMode) instead of a tap, so no stray row click fires.
        bool m_TouchPendingTap = false;
        bool m_TouchScrollMode = false;
        float m_TouchScrollAccum = 0.0f;
        vec2 m_TouchPressPos = vec2(0.0f, 0.0f);

        // v1.56.212: DPI-independent UI scale. The whole ClickGUI is laid out in
        // a virtual 1920x1080 coordinate space; m_UiScale maps physical pixels to
        // virtual units (screenH / 1080). Panels therefore keep the same physical
        // size on every resolution as they have at 1920x1080. Recalculated each
        // frame in OnRender.
        float m_UiScale = 1.0f;

        // Animation timing. ANIM_DURATION matches the HTML transition:
        // `transition: left/top 0.55s cubic-bezier(0.16, 1, 0.3, 1)`.
        static constexpr float ANIM_DURATION = 0.55f;
        // v1.56.60: per-element animation duration (seconds).
        // EXPAND_ANIM_DURATION — expandable children slide + panel collapse slide.
        // Uses EaseBothDirections for finish-easing in both expand and collapse.
        static constexpr float EXPAND_ANIM_DURATION = 0.28f;

        // v1.56.60: per-panel collapse animation progress (0 = expanded, 1 = collapsed).
        // Lerps toward (m_aPanelCollapsed[i] ? 1.0 : 0.0) each frame. Used to slide
        // the panel body up/down with the same easing as expandable rows.
        float m_aPanelCollapseAnim[NUM_PANELS] = {};

        // v1.56.72: Yoga layout cache. Yoga tree is rebuilt + recalculated every
        // frame in the original code (4 panels × 60fps = 240 layouts/sec) even when
        // nothing changed. We cache the layout per panel and only rebuild when the
        // "row membership" changes — i.e. when an expandable's m_AnimExpand crosses
        // 0 (added/removed from layout). The cache stores: the YGNodeRef root, the
        // per-row YGNodeRef array, the row count, and bodyHeightFull. The cache is
        // invalidated by setting m_aLayoutCacheValid[i] = false whenever a row's
        // expanded/m_AnimExpand>0 state changes between frames.
        struct SLayoutCache
        {
                YGNodeRef pRoot = nullptr;
                YGNodeRef aRowNodes[256] = {};
                int rowCount = 0;
                float bodyHeightFull = 0.0f;
                // Signature: a compact hash of which rows + children are in the layout.
                // We rebuild only when this changes. Uses a simple running hash of
                // (row index, child included?) bits.
                unsigned signature = 0;
        };
        SLayoutCache m_aLayoutCache[NUM_PANELS];
        bool m_aLayoutCacheDirty[NUM_PANELS] = {true, true, true, true, true, true, true, true, true, true, true}; // v1.56.176: 10 panels (v1.56.282: + Dummy Manager, v1.56.286: + Search)
        // v6.1: set during CClickGui::OnInit() to prebuild the Yoga layout
        // caches at client startup, so the first ClickGUI open does not hitch.
        bool m_bPreloadLayout = false;

        // v1.56.90: Dummies Send toggle state (per-dummy, ClickGUI-local).
        bool m_aDummySendEnabled[MAX_DUMMIES] = {};

        // v1.56.282: Dummy Manager — staged proxy changes (Reconnect (Apply)
        // button is visible only while dirty) + the last APPLIED proxy snapshot
        // (used to decide whether the MAIN connection needs a full reconnect).
        bool m_ProxyDirty = false;
        bool m_aaAppliedProxyOn[MAX_DUMMIES] = {};
        char m_aaAppliedProxy[MAX_DUMMIES][256] = {};
        // Dummy Profiles / Dummy Tee target selection (ClickGUI-local).
        bool m_aProfileTargets[MAX_DUMMIES] = {};
        bool m_aTeeTargets[MAX_DUMMIES] = {};

        bool m_FileBrowserOpen = false;
        std::vector<std::string> m_vScriptBrowserFiles;
        float m_FileBrowserScroll = 0.0f;

        // v6.3: ArrayList HUD (Visuals panel). Editor mode closes the ClickGUI
        // and shows a sample list; the HUD itself renders in game even while
        // the ClickGUI is closed. Drag position is persisted as screen ratios
        // (kx_arraylist_pos_x/y), clamped so the list never leaves the screen.
        bool m_ArrayListEditor = false;
        bool m_ArrayListDragging = false;
        vec2 m_ArrayListDragOffset = vec2(0.0f, 0.0f);
        // v6.3: relative drag anchor (press position + HUD top-left at press),
        // so the movement never drifts even if the cursor position is sampled late.
        vec2 m_ArrayListDragStartMouse = vec2(0.0f, 0.0f);
        vec2 m_ArrayListDragStartPos = vec2(0.0f, 0.0f);
        float m_ArrayListHue = 0.0f;
        float m_ArrayListRectX = 0.0f;
        float m_ArrayListRectY = 0.0f;
        float m_ArrayListRectW = 0.0f;
        float m_ArrayListRectH = 0.0f;
        bool m_ArrayListRectValid = false;
        // Enable order for the History sort: names are appended when a feature
        // turns on and removed when it turns off.
        std::vector<std::string> m_vArrayListHistory;

        // v6.4: ArrayInfo HUD — info line (logo | watermark | FPS | session |
        // tee | nick | functions), wrapped at kx_arrayinfo_max_length. Same
        // editor/drag model as the ArrayList.
        bool m_ArrayInfoEditor = false;
        bool m_ArrayInfoDragging = false;
        vec2 m_ArrayInfoDragStartMouse = vec2(0.0f, 0.0f);
        vec2 m_ArrayInfoDragStartPos = vec2(0.0f, 0.0f);
        float m_ArrayInfoHue = 0.0f;
        float m_ArrayInfoRectX = 0.0f;
        float m_ArrayInfoRectY = 0.0f;
        float m_ArrayInfoRectW = 0.0f;
        float m_ArrayInfoRectH = 0.0f;
        bool m_ArrayInfoRectValid = false;
        IGraphics::CTextureHandle m_ArrayInfoLogo;

        // v6.7: ArrayPlayer HUD — now-playing media card. Same editor/drag
        // model as ArrayInfo; with Dynamic Scale enabled the bottom-right
        // corner resizes the card instead of moving it.
        bool m_ArrayPlayerEditor = false;
        bool m_ArrayPlayerDragging = false;
        bool m_ArrayPlayerResizing = false;
        vec2 m_ArrayPlayerDragStartMouse = vec2(0.0f, 0.0f);
        vec2 m_ArrayPlayerDragStartPos = vec2(0.0f, 0.0f);
        vec2 m_ArrayPlayerResizeStartMouse = vec2(0.0f, 0.0f);
        int m_ArrayPlayerResizeStartW = 0;
        int m_ArrayPlayerResizeStartH = 0;
        float m_ArrayPlayerHue = 0.0f;
        float m_ArrayPlayerRectX = 0.0f;
        float m_ArrayPlayerRectY = 0.0f;
        float m_ArrayPlayerRectW = 0.0f;
        float m_ArrayPlayerRectH = 0.0f;
        bool m_ArrayPlayerRectValid = false;
        IGraphics::CTextureHandle m_ArrayPlayerArt;
        uint64_t m_ArrayPlayerArtSerial = 0;
        // v6.7: media transport buttons (previous / play-pause / next).
        // Screen-space rects stored by RenderArrayPlayer for the click handlers.
        float m_aArrayPlayerBtnRect[3][4] = {};
        bool m_ArrayPlayerBtnRectValid = false;
        bool m_ArrayPlayerBtnWasDown = false; // edge latch for the HUD-only path

        // v6.13: ArrayAgent HUD — AI chat panel (chat state in CGameClient::m_Agent).
        // Same editor/drag/resize model as ArrayPlayer, plus chat interaction:
        // input field editing, model/effort dropdowns, message scroll.
        bool m_AgentEditor = false;
        bool m_AgentCollapsed = false; // header-only state (panel-style collapse)
        float m_AgentCollapseAnim = 1.0f; // body collapse animation 0..1 (like the panel bodies)
        // ClickGUI open/close fly-in anchor (same trick as the panels: the
        // panel is lerped from a random offscreen point by m_AnimProgress).
        vec2 m_AgentOffscreenPos = vec2(0.0f, 0.0f);
        bool m_AgentOffscreenValid = false;
        // v6.15: ClickGUI open/close fly-in anchors for the array HUDs (same
        // treatment as the panels / ArrayAgent: lerp by m_AnimProgress).
        vec2 m_ArrayListOffscreenPos = vec2(0.0f, 0.0f);
        bool m_ArrayListOffscreenValid = false;
        vec2 m_ArrayInfoOffscreenPos = vec2(0.0f, 0.0f);
        bool m_ArrayInfoOffscreenValid = false;
        vec2 m_ArrayPlayerOffscreenPos = vec2(0.0f, 0.0f);
        bool m_ArrayPlayerOffscreenValid = false;
        // Eases the agent collapse animation; must run EVERY frame (also on the
        // HUD-only early path, which skips UpdateAnimations).
        void UpdateAgentPanelAnim(float dt);
        // Show Mode = In Game+ClickGUI: the editor edits either the game or the
        // ClickGUI position (the ClickGUI Editor button sets this).
        bool m_AgentEditorGuiPass = false;
        bool m_ArrayListEditorGuiPass = false;
        bool m_ArrayInfoEditorGuiPass = false;
        bool m_ArrayPlayerEditorGuiPass = false;
        // Scrollbar drag state (screen-space thumb rect cached by RenderArrayAgent).
        bool m_AgentScrollbarDrag = false;
        float m_AgentScrollbarGrabOffset = 0.0f;
        float m_aAgentScrollbarThumbRect[4] = {};
        bool m_AgentStickBottom = true; // auto-scroll while at the bottom
        bool m_AgentDragging = false;
        bool m_AgentResizing = false;
        vec2 m_AgentDragStartMouse = vec2(0.0f, 0.0f);
        vec2 m_AgentDragStartPos = vec2(0.0f, 0.0f);
        vec2 m_AgentResizeStartMouse = vec2(0.0f, 0.0f);
        int m_AgentResizeStartW = 0;
        int m_AgentResizeStartH = 0;
        float m_AgentRectX = 0.0f;
        float m_AgentRectY = 0.0f;
        float m_AgentRectW = 0.0f;
        float m_AgentRectH = 0.0f;
        bool m_AgentRectValid = false;
        // Chat UI state (screen-space geometry cached by RenderArrayAgent).
        float m_AgentScroll = 0.0f;
        float m_AgentScrollTarget = 0.0f; // wheel target; the offset eases toward it
        bool m_AgentInputEditing = false;
        int m_AgentInputCursor = 0; // byte offset in the agent input buffer
        int m_AgentDropdown = 0;    // 0 none, 1 model, 2 effort
        int m_AgentDropdownHover = -1;
        float m_aAgentDropdownRect[4] = {}; // the open dropdown's popup rect
        float m_aAgentModelBtnRect[4] = {};
        float m_aAgentEffortBtnRect[4] = {};
        float m_aAgentSendRect[4] = {};
        float m_aAgentInputRect[4] = {};
        int m_AgentCopyHover = -1; // message index whose copy button is hovered
        // Copy-button rects per message (x,y,w,h ×4), rebuilt each frame.
        std::vector<float> m_AgentCopyRects;
        // Clickable block headers ([ Code Execution > ] / Reasoning) rebuilt
        // each frame: rects (x,y,w,h ×4) + message index + kind (0 tool, 1 reasoning).
        std::vector<float> m_AgentToggleRects;
        std::vector<int> m_AgentToggleMsgIdx;
        std::vector<int> m_AgentToggleKind;
        // v6.14: session list (main page) click targets, rebuilt each frame.
        float m_aAgentNewSessionRect[4] = {};
        std::vector<float> m_AgentSessionRects;
        std::vector<std::string> m_AgentSessionIds;
        bool m_AgentWasDown = false;

        // v1.56.60: advance all per-row / per-panel animations toward their targets.
        // Called once per frame from OnRender before any drawing.
        void UpdateAnimations(float dt);

        // v1.56.176: refresh the Info panel's dynamic row text buffers
        // (client name/version/hash + AVG FPS) based on the "Show spoofed"
        // toggle and live config. Called from OnRender each frame.
        void UpdateInfoRows();
        void UpdatePathfinderLabels();
        void UpdateCodeExecRows();
        void UpdateTasRows();
        // v1.56.282: Dummy Manager — per-frame sync of the Dummy Manager panel
        // rows (dummy limit slider, proxy toggle+input buffers, profile/tee
        // target toggles) from CBotNet::m_Dummy. Called from OnRender.
        void UpdateDummyManagerRows();
        // v1.56.282: Dummy Manager — push staged proxies to the engine, reconnect
        // dummies whose proxy changed (main: full reconnect if its proxy changed),
        // snapshot the applied state and clear m_ProxyDirty.
        void ApplyProxiesAndReconnect();
        void OpenScriptPicker();
        void OnScriptPicked(const char *pPath, bool ViaStorage);
        void ExecuteSelectedScript();
        void RefreshScriptBrowserList();
        void RenderFileBrowser(float alpha);
        void HandleFileBrowserClick(vec2 mousePos);

        // v6.3: ArrayList HUD — enabled-feature list rendered in game.
        // ArrayListBuildEnabled builds the REAL enabled list (no editor sample);
        // both the ArrayList and the ArrayInfo "X Functions" count use it so
        // they can never disagree (v6.7).
        void ArrayListBuildEnabled(std::vector<std::string> &vOut) const;
        void ArrayListBuildList(std::vector<std::string> &vOut) const;
        void ArrayListUpdateHistory(const std::vector<std::string> &vEnabled);
        void UpdateArrayList(float dt);
        void RenderArrayList(float alpha, bool GuiPass = false);
        bool ArrayListHitTest(vec2 mousePos) const;
        bool ShouldRenderArrayList() const;
        bool ArrayListPositionModified() const;
        void ResetArrayListPosition();

        // v6.4: ArrayInfo HUD — info line rendered in game.
        void UpdateArrayInfo(float dt);
        void RenderArrayInfo(float alpha, bool GuiPass = false);
        bool ArrayInfoHitTest(vec2 mousePos) const;
        bool ShouldRenderArrayInfo() const;
        bool ArrayInfoPositionModified() const;
        void ResetArrayInfoPosition();

        // v6.7: ArrayPlayer HUD — now-playing media card rendered in game.
        void UpdateArrayPlayer(float dt);
        void RenderArrayPlayer(float alpha, bool GuiPass = false);
        bool ArrayPlayerHitTest(vec2 mousePos) const;
        bool ArrayPlayerResizeHitTest(vec2 mousePos) const;
        bool ShouldRenderArrayPlayer() const;
        bool ArrayPlayerPositionModified() const;
        void ResetArrayPlayerPosition();

        // v6.13: ArrayAgent HUD — AI chat panel. Interaction helpers are
        // called from OnInput (GUI closed) and HandleMouseDown (GUI open).
        void UpdateArrayAgent(float dt);
        void RenderArrayAgent(float alpha, bool GuiPass = false);
        bool ArrayAgentHitTest(vec2 mousePos) const;
        // Only the panel HEADER is draggable (the chat body must stay clickable).
        bool ArrayAgentHeaderHitTest(vec2 mousePos) const;
        bool ArrayAgentResizeHitTest(vec2 mousePos) const;
        bool ShouldRenderArrayAgent() const;
        bool ArrayAgentPositionModified() const;
        void ResetArrayAgentPosition();
        // Returns true when the click was consumed by the agent panel.
        bool HandleAgentClick(vec2 mousePos);
        // Routes keyboard/text events to the chat input while it is edited.
        bool HandleAgentTextInput(const IInput::CEvent &Event);

        // Panel geometry — scaled up again 1.2x in v1.56.39 for readability.
        static constexpr float PANEL_WIDTH = 300.0f;
        static constexpr float HEADER_HEIGHT = 38.0f;
        static constexpr float BODY_PADDING = 6.0f;
        static constexpr float ROW_GAP = 4.0f;
        // Maximum visible body height. When content exceeds this, the body becomes
        // scrollable via mouse wheel. Fits ~10 toggle rows (30px each + gaps).
        static constexpr float MAX_BODY_HEIGHT = 600.0f;
        // Scroll step per wheel notch (px) — roughly one toggle row + gap.
        static constexpr float SCROLL_STEP = 34.0f;
        // Per-panel scroll offset (px, 0 = top). 'stored' preserves the user's
        // scroll across panel collapse/expand; 'working' is the clamped value
        // used for rendering (copied from stored each frame when scrollable).
        float m_aPanelScroll[NUM_PANELS] = {};
        float m_aPanelScrollStored[NUM_PANELS] = {};
        // v1.56.284: smooth scrolling — m_aPanelScrollStored approaches this
        // target exponentially each frame (inertia-like deceleration).
        float m_aPanelScrollTarget[NUM_PANELS] = {};

        // Background dimming: computed from m_BgBlackout (0-100) / 100.0f.
        // Was hardcoded BG_DIM_ALPHA = 0.30f before v1.56.199.

        // Per-panel fixed "home" position (top-left corner, screen-space px).
        // v1.56.175: now non-static — returns the home position of the SLOT the
        // given panel currently occupies (respects drag-to-sort order). For the
        // raw slot position use SlotHomePos(slot).
        // v1.56.176: SlotHomePos is also non-static now — slot 5 (Info) reads
        // m_aPanelCurrentHeight of the panel in slot 4 to stack below it.
        vec2 PanelHomePos(int panelIdx) const;
        // Home position of slot N. v1.56.176: non-static (slot 5 depends on
        // the current height of the panel in slot 4).
        vec2 SlotHomePos(int slot) const;
        // v1.56.299: effective panel layout offsets / drag-to-sort. The master
        // KxUiSettingsOn toggle owns every ClickGUI setting: while it is off
        // the built-in defaults are used, so saved UI settings never leak into
        // the layout.
        void EffectivePanelLayout(float &StartX, float &StartY, float &IndentX, float &IndentY) const;
        bool EffectiveDragToSort() const;
        // v1.56.212: virtual screen size in virtual units (width preserves the
        // physical aspect ratio). Used by all layout/fit logic so panels scale
        // consistently at any resolution (DPI-independent).
        float VScreenWidth() const;
        float VScreenHeight() const;
        // v1.56.212: Graphics()->ClipEnable operates in PHYSICAL pixels (it
        // ignores the MapScreen transform and clamps against ScreenWidth()/
        // ScreenHeight()). This helper converts a virtual-space rect to physical
        // pixels before clipping, so the scissor matches the scaled drawing.
        void ClipEnableVirtual(float x, float y, float w, float h);
        // v1.56.175: which slot the given panel currently occupies (index into
        // m_aPanelOrder). Returns 0 if not found (shouldn't happen).
        int SlotOf(int panelIdx) const;

        // Cubic-bezier easing exactly matching CSS cubic-bezier(0.16, 1, 0.3, 1).
        static float CubicBezierEase(float t);

        // v1.56.61: Direction-aware finish-easing. Applies CubicBezierEase (fast-start,
        // slow-end) regardless of whether the animation is opening or closing — so
        // BOTH directions feel like "finish-easing" (element lands/settles at the end
        // of its motion).
        //   rawProgress: current animation value (0..1)
        //   target: where it's heading (0.0 = closing/collapsing, 1.0 = opening/expanding)
        // When opening (target=1): returns CubicBezierEase(rawProgress) — fast start, slow end.
        // When closing (target=0): returns 1 - CubicBezierEase(1 - rawProgress) — same curve
        //   mirrored, so the element quickly starts vanishing then slowly finishes vanishing.
        static float EaseBothDirections(float rawProgress, float target);

        // Pick a random offscreen position for a panel (one of 4 sides: L/R/T/B).
        vec2 PickRandomOffscreenPos(int panelIdx, float screenW, float screenH) const;

        // Render one panel at the given screen position with the given alpha.
        void RenderPanel(int panelIdx, vec2 pos, float alpha);
        IGraphics::CTextureHandle m_aPanelIcons[NUM_PANELS];
        IGraphics::CTextureHandle m_aPanelIconOutlines[NUM_PANELS];
        IGraphics::CTextureHandle m_ToggleCrossIcon;
        IGraphics::CTextureHandle m_ToggleCheckIcon;

        // Hit-test helpers (screen-space px).
        bool PointInRect(vec2 p, float x, float y, float w, float h) const;

        // Bring a panel to the top of the z-order.
        void BringToFront(int panelIdx);

        // UX event handling (called from OnInput / OnCursorMove).
        void HandleMouseDown(vec2 mousePos);
        void HandleMouseUp(vec2 mousePos);

        // Scroll the panel under mousePos (topmost hit) by dir (signed SCROLL_STEP).
        // Returns true if a panel was scrolled. Shared by mouse wheel and touch swipe.
        bool ScrollPanelAt(vec2 mousePos, float dir);

        // Find which row a click hit. Returns row/child indices via out-params.
        // panelIdx is an input (which panel to test). Returns true if a row was hit.
        // v6.17: outSubChild — grandchild inside a Custom row of an expandable
        // (outChild = the Custom row, outSubChild = its zone child; -1 = none).
        bool HitTestRow(vec2 mousePos, int panelIdx, int &outRow, int &outChild, int &outSubChild, float &outRowX, float &outRowY, float &outRowW, float &outRowH, bool SortVisuals = true);

        // Dropdown popup rendering + hit testing.
        void DrawDropdownRow(const void *pRow, const CScreenRect &Rect, float LabelOffset, float FontSize, ColorRGBA TextColor, float Alpha);
        void RenderDropdownPopup(float alpha);
        bool HandleDropdownClick(vec2 mousePos);

        void DrawExpandableHeader(const void *pRow, const CScreenRect &Rect, float LabelOffset, ColorRGBA TextColor, float Alpha);
        void DrawExpandableGroup(const CScreenRect &Header, float ChildrenHeight, float Alpha);

        // v6.16: Color row picker popup (SRow lives in the .cpp anon namespace,
        // so the open row is held as void* like the tooltip/input machinery).
        void RenderColorPopup(float alpha);
        bool HandleColorPopupClick(vec2 mousePos);
        // Updates the open picker's color from m_MousePos during an active drag
        // (SV square / hue strip / component sliders).
        void UpdateColorPopupDrag();
        void CloseColorPopup();

        // Input field text editing. Returns pointer to the row being edited
        // (defined in .cpp where SRow is visible), or nullptr. We use void* to
        // avoid forward-declaring the anonymous-namespace SRow in the header.
        void *GetEditingInputRowPtr();
        void HandleTextInput(const IInput::CEvent &Event);

        // Input rendering and hit-testing share text metrics and clipping.
        void RenderInputField(void *pRow, const CScreenRect &Rect, const CScreenRect &Clip, ColorRGBA TextColor, float Alpha, float TextOffsetY);
        vec2 InputCaretPosition(const char *pText, int ByteOffset, vec2 TextPos, float FontSize = 17.0f);
        int InputCaretFromX(const char *pText, vec2 TextPos, float MouseX, float FontSize = 17.0f);
        void InputStopEditing(bool Commit = true);
        void InputEnsureCaretVisible();
        void InputUpdateSelFromAnchor();
        void InputSetCaret(int Pos, bool ExtendSelection);
        void InputApplyMouseCaret(vec2 MousePos, bool ExtendSelection);
        void InputFieldMousePress(vec2 MousePos);

        // v1.56.170 BUG8: unified input commit. Applies the row's m_aInputBuf
        // to the corresponding config/botnet field. Called from BOTH the
        // mouse-click commit path (focus loss) AND HandleTextInput (Enter/Escape).
        // Before this, only the mouse-click path applied Spoofer/Block/Binds/Dist
        // fields — pressing Enter left them unapplied (only ClickGUI Color and
        // Line color were handled in HandleTextInput). pRow is the SRow being
        // edited (already has m_aInputBuf synced from m_InputBuf by the caller).
        void ApplyInputCommit(void *pRow);

        // Tail half of the toggle dispatch else-if chain in HandleMouseDown
        // (see .cpp — the full chain tripped MSVC's C1061 block-nesting
        // limit). Runs as the chain's final else-if; returns true when a
        // branch matched. pTarget/pRow/pPanel are SRow*/SRow*/SPanel* —
        // void* like ApplyInputCommit because SRow/SPanel live in an
        // anonymous namespace in the .cpp.
        bool HandleToggleTail(void *pTarget, void *pRow, void *pPanel);

        // Low-level draw helpers (all screen-space px).
        void DrawRoundedRect(float x, float y, float w, float h, float radius, int corners, ColorRGBA color);
        // v6.3: real 1 px rounded-rect stroke (line polyline), optionally
        // suppressing the top/bottom edges for touching blocks.
        void DrawRoundedOutline(float x, float y, float w, float h, float radius, ColorRGBA color, bool DrawTop, bool DrawBottom);
        void DrawText(float x, float y, float size, const char *pText, ColorRGBA color, int align = 0);
        // v1.56.284: ClickGUI-styled ToolTip near the cursor (word-wrapped,
        // rounded panel + accent border). Drawn on top of all panels.
        void RenderToolTip(float alpha);

        // Legacy BG Blur fallback. m_SceneFB holds the raw screen capture (horizontal
        // pass source), m_BlurFbTmp receives the horizontally blurred screen
        // (vertical pass source). Two separate images are used because re-writing
        // the same frame buffer image twice in one frame is not reliably visible
        // to the sampler afterwards.
        IGraphics::CFrameBufferHandle m_SceneFB;     // full resolution capture
        IGraphics::CFrameBufferHandle m_BlurFbTmp;   // full resolution, horizontal result
        int m_BlurFbScreenWidth = 0; // screen size at creation time (resize detection)
        int m_BlurFbScreenHeight = 0;

        void DestroyBlurFbos();
        void EnsureBlurFbos();
        void RenderBlurBackground(float Fade); // capture + two separable gaussian passes
};

#endif // GAME_CLIENT_COMPONENTS_KINETIX_CLICKGUI_CLICKGUI_H
