// Multi Transform -- a multi-stage animated transform for DaVinci Resolve.
//
// Phase 1: the animation engine drives a CPU reference renderer. The CUDA path
// (Phase 2) and motion blur (Phase 3) reuse the same header-only maths, so this
// renderer stays as the correctness oracle they are diffed against.
//
// Two host facts shape the design, both measured in Phase 0:
//   1. Resolve supports neither parametric (curve) parameters nor custom
//      parameter-panel interacts, so the plugin owns its own animation.
//   2. Resolve passes timeline-absolute times and reports a meaningless clip
//      frame range, so the plugin cannot discover where the clip starts. The
//      "Set Start to Playhead" button captures it instead.

#include "MultiTransformPlugin.h"

#include "AnimEngine.h"
#include "ClipTime.h"
#include "EditBlock.h"
#include "Preset.h"
#include "CurvePreset.h"
#include "PresetIO.h"
#include "platform/Platform.h"
#include "ButtonRow.h"

// The Inspector's tabs, in InspectorSection order (see ParamNames.h). The ids
// are what a button row stores; they are never shown and must not change.
static const std::vector<mtx::TabSpec> kTabsMain = {
    { "stage", "Stage" }, { "base", "Base" }, { "a", "A" }, { "b", "B" }, { "easing", "Easing" } };
static const std::vector<mtx::TabSpec> kTabsMore = {
    { "render", "Render" }, { "overlay", "Overlay" }, { "quick", "Quick" }, { "presets", "Presets" } };
/// Both rows in order: what the single fallback Choice lists.
static const std::vector<mtx::TabSpec> kTabsAll = [] {
    std::vector<mtx::TabSpec> v = kTabsMain;
    v.insert(v.end(), kTabsMore.begin(), kTabsMore.end());
    return v;
}();
#include "ParamNames.h"
#include "Sampler.h"
#include "TransformMath.h"
#include "interact/OverlayInteract.h"
// The GPU path is CUDA on Windows and Metal on macOS: one per platform, chosen
// at compile time. Resolve on a Mac uses Metal, and there is no CUDA there.
#if defined(__APPLE__)
#include "render/MetalRender.h"
#else
#include "render/CudaRender.h"
#endif

#include <memory>
#include "FrameBounds.h"
#include "Defocus.h"

#include <algorithm>
#include <functional>
#include <cstring>
#include <mutex>

#include "ofxDrawSuite.h"
#include "ofxsInteract.h"
#include "ofxsLog.h"
#include "ofxsProcessing.h"
#include "ofxsSupportPrivate.h"

using namespace mtx;

#define kSupportsTiles              false
#define kSupportsMultiResolution    false
#define kSupportsMultipleClipPARs   false

namespace {

/** @brief The sampler's depth for an OFX image, or -1 for one it cannot read.
 *
 * The host may only hand over depths the plugin declared, so -1 is a host bug
 * rather than a user state -- but a depth the sampler cannot read would walk
 * off the end of the buffer, so it is refused rather than assumed. */
int PixelDepthOf(OFX::BitDepthEnum d)
{
    switch (d)
    {
        case OFX::eBitDepthUByte:  return mtx::kDepthByte;
        case OFX::eBitDepthUShort: return mtx::kDepthShort;
        case OFX::eBitDepthHalf:   return mtx::kDepthHalf;
        case OFX::eBitDepthFloat:  return mtx::kDepthFloat;
        default:                   return -1;
    }
}

} // namespace

////////////////////////////////////////////////////////////////////////////////
// Processor
//
// Deriving from OFX::ImageProcessor buys two things: the host's GPU/CPU
// dispatch, and multi-threading of the CPU path (the base class slices the
// render window across cores). Both paths call the same header-only maths.

class TransformProcessor : public OFX::ImageProcessor
{
public:
    explicit TransformProcessor(OFX::ImageEffect& p_Instance)
        : OFX::ImageProcessor(p_Instance)
    { }

    void setSrcImg(OFX::Image* p_SrcImg) { _srcImg = p_SrcImg; }

    /// Where the source's pixel (0,0) sits relative to the destination's.
    /// Zero on the Edit page; non-zero in Fusion when the input is cropped to
    /// its domain of definition. See ImageView::originX.
    void setSrcOrigin(int x, int y) { _srcOriginX = x; _srcOriginY = y; }

    void setParams(const mtx::SampleTransforms& p_Transforms,
                   mtx::FilterMode p_Filter, mtx::EdgeMode p_Edge)
    {
        _transforms = p_Transforms;
        _filter     = p_Filter;
        _edge       = p_Edge;
    }

    /// Blur radius in render pixels (the canonical radius times the render
    /// scale). Zero, or anything DefocusActive rejects, leaves the render as it
    /// always was.
    void setDefocus(float p_RadiusPx) { _defocus = p_RadiusPx; }

#if defined(__APPLE__)
    virtual void processImagesMetal() override;
#else
    virtual void processImagesCUDA() override;
#endif
    virtual void multiThreadProcessImages(OfxRectI p_ProcWindow) override;

    /** @brief The CPU render with the blur applied.
     *
     *  Cannot ride on process(): that splits the render window into strips and
     *  hands one to each thread, but a blur needs the whole frame -- plus a
     *  border round it, so the frame's edges blur against the real image
     *  beyond them -- before any pixel of the result is known. So it runs
     *  three whole-frame phases instead, each spread across the host's
     *  threads: render the transform into a padded float buffer, blur it, and
     *  store the interior at the destination's depth. */
    void processDefocusedCpu();

private:
    /** @brief Describe the source image for the samplers. */
    mtx::ImageView srcView() const
    {
        mtx::ImageView v;
        v.data = nullptr; v.width = 0; v.height = 0; v.rowStrideBytes = 0;
        v.depth = mtx::kDepthFloat;
        if (!_srcImg) return v;

        // A depth the sampler cannot read is treated as no source at all,
        // which renders transparent rather than reading past the buffer.
        const int depth = PixelDepthOf(_srcImg->getPixelDepth());
        if (depth < 0) return v;

        const OfxRectI b = _srcImg->getBounds();
        v.data           = static_cast<const unsigned char*>(_srcImg->getPixelData());
        v.width          = b.x2 - b.x1;
        v.height         = b.y2 - b.y1;
        v.rowStrideBytes = _srcImg->getRowBytes();
        v.depth          = depth;
        v.originX        = _srcOriginX;
        v.originY        = _srcOriginY;
        return v;
    }

    /// The destination's depth, or -1. render() refuses the frame before this
    /// can be -1, so the processor can assume it is valid.
    int dstDepth() const { return PixelDepthOf(_dstImg->getPixelDepth()); }

    /// A source worth sampling: present, non-empty, with pixels behind it.
    /// Fusion fails all three in turn while scrubbing -- a null image, then a
    /// zero-sized one, then one with no data -- and each used to be a different
    /// way to read memory that was not there.
    bool haveSrc() const { return _srcImg && !srcView().Empty(); }

    OFX::Image*            _srcImg = nullptr;
    mtx::SampleTransforms  _transforms{};
    mtx::FilterMode        _filter = mtx::kFilterBilinear;
    mtx::EdgeMode          _edge   = mtx::kEdgeBlack;
    int                    _srcOriginX = 0;
    int                    _srcOriginY = 0;
    float                  _defocus    = 0.0f;
};

namespace {

/** Runs fn(begin, end) over [0, lines) split across the host's threads, and
 *  returns once every thread has finished -- so consecutive jobs are ordered,
 *  which each blur pass depends on. */
class LinesJob : public OFX::MultiThread::Processor
{
public:
    LinesJob(int lines, std::function<void(int, int)> fn) : _lines(lines), _fn(std::move(fn)) {}

    void run()
    {
        if (_lines <= 0) return;
        const unsigned cpus = std::max(1u, std::min(OFX::MultiThread::getNumCPUs(),
                                                    static_cast<unsigned>(_lines)));
        multiThread(cpus);
    }

    void multiThreadFunction(unsigned int id, unsigned int n) override
    {
        const int per   = (_lines + static_cast<int>(n) - 1) / static_cast<int>(n);
        const int begin = static_cast<int>(id) * per;
        const int end   = std::min(_lines, begin + per);
        if (begin < end) _fn(begin, end);
    }

private:
    int _lines;
    std::function<void(int, int)> _fn;
};

} // namespace

#if defined(__APPLE__)

void TransformProcessor::processImagesMetal()
{
    // The Metal twin of processImagesCUDA below: same arguments, same rule that
    // a missing source still clears the destination. Pixel data here is an
    // id<MTLBuffer>, not a CPU pointer, which the launcher bridges.
    const mtx::ImageView sv = srcView();
    const bool live = !sv.Empty();

    void* dstData = _dstImg->getPixelData();
    if (!dstData) return;

    const OfxRectI db = _dstImg->getBounds();
    const int dstWidth    = db.x2 - db.x1;
    const int dstHeight   = db.y2 - db.y1;
    const int dstRowBytes = _dstImg->getRowBytes();

    RunMultiTransformMetal(_pMetalCmdQ,
                               live ? sv.data : nullptr, sv.width, sv.height,
                               sv.rowStrideBytes, sv.depth,
                               dstData, dstWidth, dstHeight, dstRowBytes, dstDepth(),
                               _transforms,
                               static_cast<int>(_filter), static_cast<int>(_edge),
                               sv.originX, sv.originY, _defocus);
}

#else

void TransformProcessor::processImagesCUDA()
{
    // Deliberately no early return on a missing source. The launcher clears the
    // destination in that case, and it must: returning here left the host's
    // buffer holding its previous contents, which is a stale frame exactly when
    // a node's input disappears mid-scrub. An empty view is passed as nulls so
    // the launcher takes that path too.
    const mtx::ImageView sv = srcView();
    const bool live = !sv.Empty();

    void* dstData = _dstImg->getPixelData();
    if (!dstData) return;

    const OfxRectI db = _dstImg->getBounds();
    const int dstWidth    = db.x2 - db.x1;
    const int dstHeight   = db.y2 - db.y1;
    const int dstRowBytes = _dstImg->getRowBytes();

    RunMultiTransformCuda(_pCudaStream,
                              live ? sv.data : nullptr, sv.width, sv.height,
                              sv.rowStrideBytes, sv.depth,
                              dstData, dstWidth, dstHeight, dstRowBytes, dstDepth(),
                              _transforms,
                              static_cast<int>(_filter), static_cast<int>(_edge),
                              sv.originX, sv.originY, _defocus);
}

#endif

void TransformProcessor::multiThreadProcessImages(OfxRectI p_ProcWindow)
{
    const OfxRectI db = _dstImg->getBounds();

    // No usable source -- absent, empty or data-less -- renders transparent.
    // The sampler would now return black texel by texel for an empty image as
    // well, but taking the branch here is both faster and skips the ghost.
    const int depth      = dstDepth();
    const int pixelBytes = 4 * mtx::BytesPerChannel(depth);

    if (!haveSrc())
    {
        // All-zero bytes are zero in every depth, so one memset serves them all.
        const size_t rowBytes = static_cast<size_t>(p_ProcWindow.x2 - p_ProcWindow.x1) * pixelBytes;
        for (int y = p_ProcWindow.y1; y < p_ProcWindow.y2; ++y)
        {
            void* row = _dstImg->getPixelAddress(p_ProcWindow.x1, y);
            if (row) std::memset(row, 0, rowBytes);
        }
        return;
    }

    const mtx::ImageView sv = srcView();

    for (int y = p_ProcWindow.y1; y < p_ProcWindow.y2; ++y)
    {
        if (_effect.abort()) break;

        unsigned char* dstPix =
            static_cast<unsigned char*>(_dstImg->getPixelAddress(p_ProcWindow.x1, y));
        if (!dstPix) continue;

        for (int x = p_ProcWindow.x1; x < p_ProcWindow.x2; ++x, dstPix += pixelBytes)
        {
            float out[4];
            mtx::RenderPixel(sv, _transforms,
                             static_cast<float>(x - db.x1) + 0.5f,
                             static_cast<float>(y - db.y1) + 0.5f,
                             _filter, _edge, out);
            mtx::StorePixel(dstPix, depth, out);
        }
    }
}

void TransformProcessor::processDefocusedCpu()
{
    // Nothing to blur: the ordinary path already clears to transparent.
    if (!haveSrc()) { multiThreadProcessImages(_renderWindow); return; }

    const OfxRectI db = _dstImg->getBounds();
    const OfxRectI rw = _renderWindow;
    const int ww = rw.x2 - rw.x1, wh = rw.y2 - rw.y1;
    if (ww <= 0 || wh <= 0) return;

    const int    pad = mtx::DefocusPad(_defocus);
    const int    pw  = ww + 2 * pad, ph = wh + 2 * pad;
    const size_t n   = static_cast<size_t>(pw) * static_cast<size_t>(ph) * 4;

    std::unique_ptr<float[]> a, b;
    try { a.reset(new float[n]); b.reset(new float[n]); }
    catch (const std::bad_alloc&)
    {
        // A huge radius on a huge frame. A sharp frame beats no frame.
        multiThreadProcessImages(_renderWindow);
        return;
    }

    const mtx::ImageView sv = srcView();

    // Phase 1: the transform, into the padded buffer. The border pixels are
    // real renders of what lies beyond the window -- image or transparency --
    // which is what lets the window's edges blur honestly.
    LinesJob(ph, [&](int y0, int y1) {
        for (int py = y0; py < y1; ++py)
        {
            const int y = rw.y1 - pad + py;
            float* row = a.get() + static_cast<size_t>(py) * pw * 4;
            for (int px = 0; px < pw; ++px)
            {
                const int x = rw.x1 - pad + px;
                mtx::RenderPixel(sv, _transforms,
                                 static_cast<float>(x - db.x1) + 0.5f,
                                 static_cast<float>(y - db.y1) + 0.5f,
                                 _filter, _edge, row + static_cast<size_t>(px) * 4);
            }
        }
    }).run();

    if (_effect.abort()) return;

    // Phase 2: three rounds of rows-then-columns, each pass a separate job so
    // it starts only once the previous one has written every line.
    const float hw = mtx::DefocusHalfWidth(_defocus);
    for (int pass = 0; pass < 3; ++pass)
    {
        LinesJob(ph, [&](int l0, int l1) {
            mtx::DefocusPassLines(a.get(), b.get(), pw, ph, hw, true, l0, l1);
        }).run();
        LinesJob(pw, [&](int l0, int l1) {
            mtx::DefocusPassLines(b.get(), a.get(), pw, ph, hw, false, l0, l1);
        }).run();
        if (_effect.abort()) return;
    }

    // Phase 3: the interior, at the destination's depth.
    const int depth      = dstDepth();
    const int pixelBytes = 4 * mtx::BytesPerChannel(depth);
    LinesJob(wh, [&](int y0, int y1) {
        for (int y = rw.y1 + y0; y < rw.y1 + y1; ++y)
        {
            unsigned char* dstPix =
                static_cast<unsigned char*>(_dstImg->getPixelAddress(rw.x1, y));
            if (!dstPix) continue;
            const float* in = a.get()
                + (static_cast<size_t>(y - rw.y1 + pad) * pw + pad) * 4;
            for (int x = 0; x < ww; ++x, dstPix += pixelBytes, in += 4)
                mtx::StorePixel(dstPix, depth, in);
        }
    }).run();
}

////////////////////////////////////////////////////////////////////////////////
// Effect instance

class MultiTransformPlugin : public OFX::ImageEffect, public mtx::FrameBoundsProvider
{
public:
    explicit MultiTransformPlugin(OfxImageEffectHandle p_Handle);

    // --- FrameBoundsProvider: the overlay reads the frame from here, never
    // from the host's region-of-definition query. See FrameBounds.h.
    bool lastFrameBounds(OfxRectD& out) const override;

    virtual void render(const OFX::RenderArguments& p_Args) override;
    virtual bool isIdentity(const OFX::IsIdentityArguments& p_Args,
                            OFX::Clip*& p_IdentityClip, double& p_IdentityTime) override;
    virtual void changedParam(const OFX::InstanceChangedArgs& p_Args,
                              const std::string& p_ParamName) override;
    virtual void getClipPreferences(OFX::ClipPreferencesSetter& p_ClipPreferences) override;
    virtual void changedClip(const OFX::InstanceChangedArgs& p_Args,
                             const std::string& p_ClipName) override;

    /** Gather every parameter into the plain structs the renderer consumes. */
    AnimParams fetchAnimParams(double p_Time) const;
    BlurParams fetchBlurParams(double p_Time) const;

    /** Source dimensions in pixels, which the transform maths is expressed in. */
    bool sourceSize(double p_Time, float& outW, float& outH) const;

private:
    void syncStageVisibility();
    void migrateTimingIfNeeded();

    // --- Presets ---
    mtx::PresetStage captureStage(int stageIndex) const;
    mtx::PresetData  capturePreset(bool wholeEffect) const;
    void             applyStage(int stageIndex, const mtx::PresetStage& s);
    void             applyPreset(const mtx::PresetData& d);

    /// Refresh the preset-folder read-out from preferences.
    void             syncPresetFolderLabel();

    /// Write stage @p i's easing into the curve library.
    void             saveCurve(int stage);

    void             copyEffect();    ///< every setting -> clipboard file
    void             pasteEffect();   ///< clipboard file -> every setting
    void             copyStage();     ///< active stage -> clipboard
    void             pasteStage();    ///< clipboard -> active stage
    void             pasteOutStage(mtx::OutStageMode mode);   ///< clipboard -> out animation
    void             flattenToFirstStage();

    /** @brief Move poses between a stage's two ends.
     *  @param mode 0 copies From onto To, 1 copies To onto From, 2 swaps them. */
    void             transferEnds(int stage, int mode);
    void             punchEndScale(int stage, double delta);   ///< B scale += delta

    /** @brief Run one QuickAction. Shared by the Inspector's Apply button and
     *  the overlay's QUICK panel, so the two can never drift apart. */
    void             runQuickAction(int action);

    /** @brief The stage the overlay is editing, clamped to a valid index. */
    int              activeStageIndex() const;
    void             savePreset(bool wholeEffect);
    bool             hasHostKeys() const;
    void             loadPreset(bool fitToClip);
    /** The playhead expressed in the units a given stage's frames use. */
    double playheadInStageFrames(int stageIndex, double absoluteTime) const;

    /** Slide a stage so its fastest moment lands on the playhead, keeping its
     *  duration and every other value untouched. */
    /** Composite a faded copy of the source at the pose being dragged. */
    void   addPreviewGhost(SampleTransforms& st, const AnimParams& a,
                           double clipTime, float w, float h) const;

    void   syncPeakToPlayhead(int stageIndex, double absoluteTime);

    /** Same target, reached by rebalancing Ease In against Ease Out instead of
     *  moving the stage. */
    void   syncPeakByEasing(int stageIndex, double absoluteTime);
    /** @brief Refresh a stage's derived Duration read-out.
     *  @param editable true in an instance-changed or interact action, where a
     *         parameter edit block is permitted and needed; false in the
     *         constructor, which is neither. */
    void updateDuration(int stageIndex, bool editable = true);
    void applyEasingPreset(int stageIndex);
    void markEasingCustom(int stageIndex);

    OFX::Clip* _dstClip = nullptr;
    OFX::Clip* _srcClip = nullptr;

    OFX::ChoiceParam*  _stageCount   = nullptr;
    OFX::ChoiceParam*  _activeStage  = nullptr;
    OFX::ChoiceParam*  _filter       = nullptr;
    OFX::ChoiceParam*  _edge         = nullptr;

    // Base transform: a static pose composed under the animation.
    OFX::DoubleParam*   _baseScale     = nullptr;
    OFX::DoubleParam*   _baseScaleY    = nullptr;
    OFX::BooleanParam*  _baseLinkScale = nullptr;
    OFX::Double2DParam* _basePos       = nullptr;
    OFX::DoubleParam*   _baseRot       = nullptr;
    OFX::DoubleParam*   _baseTiltX     = nullptr;
    OFX::DoubleParam*   _baseSwivelY   = nullptr;
    OFX::DoubleParam*   _baseOpacity   = nullptr;
    OFX::DoubleParam*   _baseDefocus   = nullptr;
    OFX::Double2DParam* _baseAnchor    = nullptr;

    /// Read-out of the preference, refreshed from settings.json rather than
    /// stored in the project.
    OFX::StringParam*  _presetFolder = nullptr;
    OFX::BooleanParam* _previewGhost = nullptr;

    /// Which end the gizmo poses. Read inside render() for the drag preview,
    /// so it must be a handle: a by-name fetch there is the race described in
    /// the constructor.
    OFX::ChoiceParam*  _editTarget   = nullptr;


    /// The last rendered frame's canonical bounds, for the overlay. Written by
    /// the render thread, read by the UI thread, hence the lock; it is four
    /// doubles, so the lock is uncontended in practice.
    void publishFrameBounds(const OfxRectI& bounds, const OfxPointD& renderScale);
    mutable std::mutex _boundsMutex;
    OfxRectD           _lastBounds{ 0.0, 0.0, 0.0, 0.0 };
    bool               _haveBounds = false;

    OFX::BooleanParam* _blurEnabled  = nullptr;
    OFX::DoubleParam*  _shutterAngle = nullptr;
    OFX::DoubleParam*  _shutterPhase = nullptr;
    OFX::IntParam*     _blurSamples  = nullptr;
    OFX::BooleanParam* _blurAdaptive = nullptr;

    struct StageParamHandles
    {
        OFX::StringParam*     curveName;
        OFX::PushButtonParam* saveCurve;
        OFX::Double2DParam* pathC1;
        OFX::Double2DParam* pathC2;
        OFX::PushButtonParam* pathReset;
        OFX::DoubleParam*   posOffset;
        OFX::DoubleParam*   scaleOffset;
        OFX::DoubleParam*   rotOffset;
        OFX::DoubleParam*   tiltOffset;
        OFX::DoubleParam*   swivelOffset;
        OFX::DoubleParam*   opacityOffset;
        OFX::DoubleParam*   defocusOffset;
        OFX::BooleanParam*  enabled;
        OFX::ChoiceParam*   timingAnchor;
        OFX::DoubleParam*   startFrame;
        OFX::DoubleParam*   endFrame;
        OFX::PushButtonParam* setStart;
        OFX::PushButtonParam* setEnd;
        OFX::DoubleParam*   duration;
        OFX::PushButtonParam* syncPeak;
        OFX::PushButtonParam* syncPeakEase;
        OFX::BooleanParam*  linkScale;
        OFX::DoubleParam*   scaleFrom;
        OFX::DoubleParam*   scaleTo;
        OFX::DoubleParam*   scaleYFrom;
        OFX::DoubleParam*   scaleYTo;
        OFX::DoubleParam*   tiltXFrom;
        OFX::DoubleParam*   tiltXTo;
        OFX::DoubleParam*   swivelYFrom;
        OFX::DoubleParam*   swivelYTo;
        OFX::Double2DParam* posFrom;
        OFX::Double2DParam* posTo;
        OFX::DoubleParam*   rotFrom;
        OFX::DoubleParam*   rotTo;
        OFX::DoubleParam*   opacityFrom;
        OFX::DoubleParam*   opacityTo;
        OFX::DoubleParam*   defocusFrom;
        OFX::DoubleParam*   defocusTo;
        OFX::Double2DParam* anchor;
        OFX::ChoiceParam*   easingPreset;
        OFX::DoubleParam*   easeIn;
        OFX::DoubleParam*   easeOut;
        OFX::DoubleParam*   anticipation;
        OFX::DoubleParam*   overshoot;
        OFX::ChoiceParam*   bounceType;
        OFX::DoubleParam*   bounceAmount;
        OFX::DoubleParam*   bounceCount;
        OFX::DoubleParam*   bounceDamping;
        OFX::DoubleParam*   bounceStart;
    };
    StageParamHandles _stage[kMaxStages];

    /// Guards the preset <-> amounts sync from re-entering itself: stamping a
    /// preset writes the amounts, and writing an amount selects Custom.
    bool _syncingEasing = false;

    /// The stage syncStageVisibility last made visible, or -1 before its first
    /// pass. Every stage is described visible -- Fusion cannot un-hide a
    /// describe-time secret, see DefineStage -- so the first pass has to hide
    /// the three inactive stages itself; after that, a stage that was hidden
    /// and stays hidden is skipped. See the comment there.
    int  _visibleStage = -1;

    /// The Inspector tab on show (InspectorSection). Navigation only, never
    /// saved: every instance opens on the Stage tab, matching the tab rows'
    /// defaults.
    int  _section = kSecStage;

    /// The section whose non-stage controls were last shown, so their few dozen
    /// host round trips are paid only when the tab actually changes; -1 forces
    /// the first pass.
    int  _appliedSection = -1;

    /// The controls that belong to no stage, per section. Stage controls are
    /// handled stage by stage in syncStageVisibility, against the active stage.
    std::vector<OFX::Param*> _sectionParams[kSecCount];

    /// Suppresses changedParam while a preset is being written in bulk.
    ///
    /// Applying a preset sets around a hundred parameters, and several of them
    /// have handlers that fight each other: writing easingPreset calls
    /// applyEasingPreset(), which overwrites the preset's own easing amounts
    /// with the named preset's canned values, while writing any amount calls
    /// markEasingCustom(), which flips the dropdown back to Custom. Left
    /// unguarded, every stage's easing comes out of a load corrupted.
    bool _applyingPreset = false;

};

MultiTransformPlugin::MultiTransformPlugin(OfxImageEffectHandle p_Handle)
    : OFX::ImageEffect(p_Handle)
{
    _dstClip = fetchClip(kOfxImageEffectOutputClipName);
    _srcClip = fetchClip(kOfxImageEffectSimpleSourceClipName);

    _stageCount  = fetchChoiceParam(kParamStageCount);
    _activeStage = fetchChoiceParam(kParamActiveStage);
    _filter     = fetchChoiceParam(kParamFilter);
    _edge       = fetchChoiceParam(kParamEdge);

    _presetFolder = fetchStringParam(kParamPresetFolder);
    _previewGhost = fetchBooleanParam(kParamPreviewGhost);
    _editTarget   = fetchChoiceParam(kParamEditTarget);


    // --- Every remaining parameter the plugin ever fetches by name ----------
    //
    // Fetched here once so that no fetch after construction can *insert*.
    //
    // The support library caches parameter handles in a std::map with no
    // lock: a fetch by name does a find and, on a miss, an insert. Fusion
    // renders one instance on several threads at once, and the overlay and
    // changedParam fetch by name on the UI thread while those renders run.
    // After construction every one of those is a read-only find, which is
    // safe; a first-time insert during a concurrent find is not. One such
    // insert -- kParamEditTarget, fetched inside render() for the drag
    // preview -- crashed Resolve twice in one evening, both times within
    // seconds of a fresh session while a gizmo drag and a Fusion scrub
    // overlapped. Nothing here is used directly; existing is the point.
    //
    // Rule for anything added later: if it is ever fetched by name, it must
    // appear in this list.
    (void)fetchBooleanParam(kParamShowCurve);
    (void)fetchBooleanParam(kParamShowLibrary);
    (void)fetchChoiceParam(kParamViewerBackdrop);
    (void)fetchBooleanParam(kParamShowQuick);
    (void)fetchBooleanParam(kParamShowTimeline);
    (void)fetchBooleanParam(kParamShowPath);
    (void)fetchBooleanParam(kParamShowOpacity);
    (void)fetchBooleanParam(kParamShowDefocus);
    (void)fetchBooleanParam(kParamDragPreview);
    (void)fetchBooleanParam(kParamLoadFromOverlay);
    (void)fetchBooleanParam(kParamQuickFromOverlay);
    (void)fetchBooleanParam(kParamSyncPeakFromOverlay);
    (void)fetchBooleanParam(kParamSyncEaseFromOverlay);
    (void)fetchChoiceParam(kParamQuickAction);
    (void)fetchPushButtonParam(kParamQuickApply);
    (void)fetchPushButtonParam(kParamBaseReset);
    (void)fetchPushButtonParam(kParamSaveEffect);
    (void)fetchPushButtonParam(kParamSaveStage);
    (void)fetchPushButtonParam(kParamLoadPreset);
    (void)fetchPushButtonParam(kParamLoadPresetFit);
    (void)fetchPushButtonParam(kParamSetFolder);
    (void)fetchPushButtonParam(kParamResetFolder);
    for (int a = 0; a < kQuickActionCount; ++a) (void)fetchPushButtonParam(QuickButtonParam(a));

    // Which controls each Inspector tab shows, for those that belong to no
    // stage. Fetched here, like everything else, so that no later fetch can
    // insert into the support library's unlocked handle map (see above).
    // Base Scale Y is deliberately absent: it has a rule of its own, see
    // syncStageVisibility. So are the overlay's always-hidden flags.
    {
        const std::vector<const char*> lists[kSecCount] = {
            /* Stage   */ { kParamStageCount },
            /* Base    */ { kParamBaseLinkScale, kParamBaseScale, kParamBasePos,
                            kParamBaseRot, kParamBaseTiltX, kParamBaseSwivelY, kParamBaseOpacity,
                            kParamBaseDefocus, kParamBaseAnchor, kParamBaseReset },
            /* A, B, Easing: stage controls only */ {}, {}, {},
            /* Render  */ { kParamBlurEnabled, kParamShutterAngle, kParamShutterPhase,
                            kParamBlurSamples, kParamBlurAdaptive, kParamFilter, kParamEdge },
            /* Overlay */ { kParamEditTarget, kParamShowCurve,
                            kParamDragPreview, kParamShowTimeline, kParamShowPath,
                            kParamShowOpacity, kParamShowDefocus, kParamShowLibrary,
                            kParamViewerBackdrop },
            /* Quick   */ {},
            /* Presets */ { kParamPresetFolder, kParamSetFolder,
                            kParamResetFolder },
        };
        for (int sec = 0; sec < kSecCount; ++sec)
            for (const char* name : lists[sec])
                if (paramExists(name)) _sectionParams[sec].push_back(getParam(name));
        for (int a = 0; a < kQuickActionCount; ++a)
            _sectionParams[kSecQuick].push_back(getParam(QuickButtonParam(a)));
    }

    _baseScale     = fetchDoubleParam  (kParamBaseScale);
    _baseScaleY    = fetchDoubleParam  (kParamBaseScaleY);
    _baseLinkScale = fetchBooleanParam (kParamBaseLinkScale);
    _basePos       = fetchDouble2DParam(kParamBasePos);
    _baseRot       = fetchDoubleParam  (kParamBaseRot);
    _baseTiltX     = fetchDoubleParam  (kParamBaseTiltX);
    _baseSwivelY   = fetchDoubleParam  (kParamBaseSwivelY);
    _baseOpacity   = fetchDoubleParam  (kParamBaseOpacity);
    _baseDefocus   = fetchDoubleParam  (kParamBaseDefocus);
    _baseAnchor    = fetchDouble2DParam(kParamBaseAnchor);

    _blurEnabled  = fetchBooleanParam(kParamBlurEnabled);
    _shutterAngle = fetchDoubleParam (kParamShutterAngle);
    _shutterPhase = fetchDoubleParam (kParamShutterPhase);
    _blurSamples  = fetchIntParam    (kParamBlurSamples);
    _blurAdaptive = fetchBooleanParam(kParamBlurAdaptive);


    for (int i = 0; i < kMaxStages; ++i)
    {
        StageParamHandles& s = _stage[i];
        s.curveName     = fetchStringParam  (StageParam(kParamCurveName,     i));
        s.saveCurve     = fetchPushButtonParam(StageParam(kParamSaveCurve,  i));
        s.pathC1        = fetchDouble2DParam(StageParam(kParamPathC1,        i));
        s.pathC2        = fetchDouble2DParam(StageParam(kParamPathC2,        i));
        s.pathReset     = fetchPushButtonParam(StageParam(kParamPathReset,   i));
        s.posOffset     = fetchDoubleParam  (StageParam(kParamPosOffset,     i));
        s.scaleOffset   = fetchDoubleParam  (StageParam(kParamScaleOffset,   i));
        s.rotOffset     = fetchDoubleParam  (StageParam(kParamRotOffset,     i));
        s.tiltOffset    = fetchDoubleParam  (StageParam(kParamTiltOffset,    i));
        s.swivelOffset  = fetchDoubleParam  (StageParam(kParamSwivelOffset,  i));
        s.opacityOffset = fetchDoubleParam  (StageParam(kParamOpacityOffset, i));
        s.defocusOffset = fetchDoubleParam  (StageParam(kParamDefocusOffset, i));
        s.enabled       = fetchBooleanParam (StageParam(kParamEnabled,       i));
        s.timingAnchor  = fetchChoiceParam  (StageParam(kParamAnchor2,       i));
        s.startFrame    = fetchDoubleParam  (StageParam(kParamStartFrame,    i));
        s.endFrame      = fetchDoubleParam  (StageParam(kParamEndFrame,      i));
        s.setStart      = fetchPushButtonParam(StageParam(kParamSetStart,    i));
        s.setEnd        = fetchPushButtonParam(StageParam(kParamSetEnd,      i));
        s.duration      = fetchDoubleParam  (StageParam(kParamDuration,      i));
        s.syncPeak      = fetchPushButtonParam(StageParam(kParamSyncPeak,    i));
        s.syncPeakEase  = fetchPushButtonParam(StageParam(kParamSyncPeakEase,i));
        s.linkScale     = fetchBooleanParam (StageParam(kParamLinkScale,     i));
        s.scaleYFrom    = fetchDoubleParam  (StageParam(kParamScaleYFrom,    i));
        s.scaleYTo      = fetchDoubleParam  (StageParam(kParamScaleYTo,      i));
        s.tiltXFrom     = fetchDoubleParam  (StageParam(kParamTiltXFrom,     i));
        s.tiltXTo       = fetchDoubleParam  (StageParam(kParamTiltXTo,       i));
        s.swivelYFrom   = fetchDoubleParam  (StageParam(kParamSwivelYFrom,   i));
        s.swivelYTo     = fetchDoubleParam  (StageParam(kParamSwivelYTo,     i));
        s.scaleFrom     = fetchDoubleParam  (StageParam(kParamScaleFrom,     i));
        s.scaleTo       = fetchDoubleParam  (StageParam(kParamScaleTo,       i));
        s.posFrom       = fetchDouble2DParam(StageParam(kParamPosFrom,       i));
        s.posTo         = fetchDouble2DParam(StageParam(kParamPosTo,         i));
        s.rotFrom       = fetchDoubleParam  (StageParam(kParamRotFrom,       i));
        s.rotTo         = fetchDoubleParam  (StageParam(kParamRotTo,         i));
        s.opacityFrom   = fetchDoubleParam  (StageParam(kParamOpacityFrom,   i));
        s.opacityTo     = fetchDoubleParam  (StageParam(kParamOpacityTo,     i));
        s.defocusFrom   = fetchDoubleParam  (StageParam(kParamDefocusFrom,   i));
        s.defocusTo     = fetchDoubleParam  (StageParam(kParamDefocusTo,     i));
        s.anchor        = fetchDouble2DParam(StageParam(kParamAnchor,        i));
        s.easingPreset  = fetchChoiceParam  (StageParam(kParamEasingPreset,  i));
        s.easeIn        = fetchDoubleParam  (StageParam(kParamEaseIn,        i));
        s.easeOut       = fetchDoubleParam  (StageParam(kParamEaseOut,       i));
        s.anticipation  = fetchDoubleParam  (StageParam(kParamAnticipation,  i));
        s.overshoot     = fetchDoubleParam  (StageParam(kParamOvershoot,     i));
        s.bounceType    = fetchChoiceParam  (StageParam(kParamBounceType,    i));
        s.bounceAmount  = fetchDoubleParam  (StageParam(kParamBounceAmount,  i));
        s.bounceCount   = fetchDoubleParam  (StageParam(kParamBounceCount,   i));
        s.bounceDamping = fetchDoubleParam  (StageParam(kParamBounceDamping, i));
        s.bounceStart   = fetchDoubleParam  (StageParam(kParamBounceStart,   i));
    }


    // Deliberately not migrating here. At construction the clip is not
    // necessarily connected, so the clip start reads back as a placeholder, and
    // the OFX spec restricts parameter edit blocks to instance-changed and
    // interact actions in any case. changedClip is the correct hook: it fires
    // once the clip is attached, which is exactly when its extent is knowable.

    // Open on whichever tab the rows show. Resolve rebuilds the instance every
    // time a clip is selected; starting on Stage regardless would put the
    // content out of step with the lit tab.
    if (!mtx::TabRowIsButtons(this, kParamTabsMain))
    {
        const int sec = mtx::GetTabRow(this, kParamTabsMain, kTabsAll);
        if (sec >= 0) _section = sec;
    }
    else if (const int m = mtx::GetTabRow(this, kParamTabsMain, kTabsMain); m >= 0)
        _section = m;
    else if (const int r = mtx::GetTabRow(this, kParamTabsMore, kTabsMore); r >= 0)
        _section = kSecFirstMore + r;

    syncStageVisibility();

    for (int i = 0; i < kMaxStages; ++i)
    {
        // Duration is derived from start/end, never authored, so it is shown
        // greyed out.
        _stage[i].duration->setEnabled(false);

        // Refreshed, but *without* an edit block and only when it is actually
        // wrong -- see updateDuration. Duration is persisted with the project,
        // so on reopening it is already correct and this writes nothing at all;
        // it is here for the case where start or end changed behind its back.
        updateDuration(i, /*editable=*/false);
    }

    // The folder read-out is not persisted with the project, so it starts blank
    // on every open and has to be filled in from preferences here.
    syncPresetFolderLabel();
}

////////////////////////////////////////////////////////////////////////////////
// Frame bounds for the overlay

namespace mtx {

FrameBoundsProvider* FrameBoundsOf(OFX::ImageEffect* effect)
{
    return dynamic_cast<MultiTransformPlugin*>(effect);
}

} // namespace mtx

void MultiTransformPlugin::publishFrameBounds(const OfxRectI& b, const OfxPointD& renderScale)
{
    // Canonical coordinates, which is what the overlay draws in: a host that
    // renders at a reduced scale (Fusion's proxy mode, Resolve's playback
    // optimisations) hands over smaller bounds, and dividing the scale back
    // out puts the gizmo on the picture rather than in its top-left quarter.
    const double sx = renderScale.x > 1e-9 ? renderScale.x : 1.0;
    const double sy = renderScale.y > 1e-9 ? renderScale.y : 1.0;

    std::lock_guard<std::mutex> lock(_boundsMutex);
    _lastBounds.x1 = b.x1 / sx;  _lastBounds.y1 = b.y1 / sy;
    _lastBounds.x2 = b.x2 / sx;  _lastBounds.y2 = b.y2 / sy;
    _haveBounds    = (b.x2 > b.x1) && (b.y2 > b.y1);
}

bool MultiTransformPlugin::lastFrameBounds(OfxRectD& out) const
{
    std::lock_guard<std::mutex> lock(_boundsMutex);
    if (!_haveBounds) return false;
    out = _lastBounds;
    return true;
}

////////////////////////////////////////////////////////////////////////////////
// Parameter plumbing

AnimParams MultiTransformPlugin::fetchAnimParams(double p_Time) const
{
    AnimParams a = AnimParams::Default();

    // Legacy timeline-absolute values are converted here, on read, rather than
    // depending on a one-time rewrite having succeeded. The rewrite needs the
    // clip's start, which is not dependable at every point in an effect's life,
    // so making the render path self-correcting removes the timing question
    // from the correctness path entirely.
    double clipStart = 0.0, clipLength = 0.0;
    if (!mtx::GetClipRange(const_cast<MultiTransformPlugin*>(this), clipStart, clipLength))
    {
        clipStart  = 0.0;
        clipLength = 0.0;
    }
    a.clipStart  = static_cast<float>(clipStart);
    a.clipLength = static_cast<float>(clipLength);

    {
        BasePose& b = a.base;
        b.scaleX    = static_cast<float>(_baseScale->getValueAtTime(p_Time));
        b.scaleY    = static_cast<float>(_baseScaleY->getValueAtTime(p_Time));
        b.linkScale = _baseLinkScale->getValueAtTime(p_Time);
        b.rot       = static_cast<float>(_baseRot->getValueAtTime(p_Time));
        b.tiltX     = static_cast<float>(_baseTiltX->getValueAtTime(p_Time));
        b.swivelY   = static_cast<float>(_baseSwivelY->getValueAtTime(p_Time));
        b.opacity   = static_cast<float>(_baseOpacity->getValueAtTime(p_Time) * 0.01);
        b.defocus   = static_cast<float>(_baseDefocus->getValueAtTime(p_Time));

        double bx = 0.0, by = 0.0;
        _basePos->getValueAtTime(p_Time, bx, by);
        b.posX = static_cast<float>(bx); b.posY = static_cast<float>(by);
        _baseAnchor->getValueAtTime(p_Time, bx, by);
        b.anchorX = static_cast<float>(bx); b.anchorY = static_cast<float>(by);
    }

    int stageCountIndex = 0;
    _stageCount->getValueAtTime(p_Time, stageCountIndex);
    a.stageCount = stageCountIndex + 1;   // dropdown is 0-based, count is 1-based

    for (int i = 0; i < kMaxStages; ++i)
    {
        const StageParamHandles& h = _stage[i];
        Stage& s = a.stages[i];

        // getValueAtTime rather than getValue: the OFX spec requires it inside
        // render actions, and it costs nothing for our non-animated parameters.
        s.enabled       = h.enabled->getValueAtTime(p_Time);

        // Each read is a suite call into the host. Reading all four stages
        // unconditionally meant ~100 calls per frame per instance even when
        // only one stage was in use -- and with several layered clips each
        // running this effect, that overhead stops being free. A stage that
        // cannot contribute is left at its (identity) defaults instead.
        if (!s.enabled || i >= a.stageCount)
        {
            s.enabled = false;
            continue;
        }

        int anchor = kAnchorClipStart;
        h.timingAnchor->getValueAtTime(p_Time, anchor);
        s.anchor = anchor;

        // The legacy-absolute conversion only applies to values that are meant
        // to be clip-relative. A stage explicitly anchored to the timeline
        // stores absolute frames on purpose, so converting them would be wrong.
        const double rawStart = h.startFrame->getValueAtTime(p_Time);
        const double rawEnd   = h.endFrame->getValueAtTime(p_Time);
        const bool   relative = (anchor != kAnchorTimeline);

        s.startFrame = static_cast<float>(
            relative ? mtx::NormaliseStageFrame(rawStart, clipStart) : rawStart);
        s.endFrame   = static_cast<float>(
            relative ? mtx::NormaliseStageFrame(rawEnd, clipStart) : rawEnd);
        s.scaleFrom     = static_cast<float>(h.scaleFrom->getValueAtTime(p_Time));
        s.scaleTo       = static_cast<float>(h.scaleTo->getValueAtTime(p_Time));
        s.rotFrom       = static_cast<float>(h.rotFrom->getValueAtTime(p_Time));
        s.rotTo         = static_cast<float>(h.rotTo->getValueAtTime(p_Time));
        s.linkScale     = h.linkScale->getValueAtTime(p_Time);
        s.scaleYFrom    = static_cast<float>(h.scaleYFrom->getValueAtTime(p_Time));
        s.scaleYTo      = static_cast<float>(h.scaleYTo->getValueAtTime(p_Time));
        s.tiltXFrom     = static_cast<float>(h.tiltXFrom->getValueAtTime(p_Time));
        s.tiltXTo       = static_cast<float>(h.tiltXTo->getValueAtTime(p_Time));
        s.swivelYFrom   = static_cast<float>(h.swivelYFrom->getValueAtTime(p_Time));
        s.swivelYTo     = static_cast<float>(h.swivelYTo->getValueAtTime(p_Time));

        // Parameters are percentages for familiarity; the engine works in 0..1.
        s.opacityFrom   = static_cast<float>(h.opacityFrom->getValueAtTime(p_Time) * 0.01);
        s.opacityTo     = static_cast<float>(h.opacityTo->getValueAtTime(p_Time) * 0.01);
        s.defocusFrom   = static_cast<float>(h.defocusFrom->getValueAtTime(p_Time));
        s.defocusTo     = static_cast<float>(h.defocusTo->getValueAtTime(p_Time));

        double x = 0.0, y = 0.0;
        h.posFrom->getValueAtTime(p_Time, x, y);
        s.posXFrom = static_cast<float>(x); s.posYFrom = static_cast<float>(y);
        h.posTo->getValueAtTime(p_Time, x, y);
        s.posXTo   = static_cast<float>(x); s.posYTo   = static_cast<float>(y);
        h.anchor->getValueAtTime(p_Time, x, y);
        s.anchorX  = static_cast<float>(x); s.anchorY  = static_cast<float>(y);
        h.pathC1->getValueAtTime(p_Time, x, y);
        s.pathC1X  = static_cast<float>(x); s.pathC1Y  = static_cast<float>(y);
        h.pathC2->getValueAtTime(p_Time, x, y);
        s.pathC2X  = static_cast<float>(x); s.pathC2Y  = static_cast<float>(y);

        s.offsetPos     = static_cast<float>(h.posOffset->getValueAtTime(p_Time));
        s.offsetScale   = static_cast<float>(h.scaleOffset->getValueAtTime(p_Time));
        s.offsetRot     = static_cast<float>(h.rotOffset->getValueAtTime(p_Time));
        s.offsetTilt    = static_cast<float>(h.tiltOffset->getValueAtTime(p_Time));
        s.offsetSwivel  = static_cast<float>(h.swivelOffset->getValueAtTime(p_Time));
        s.offsetOpacity = static_cast<float>(h.opacityOffset->getValueAtTime(p_Time));
        s.offsetDefocus = static_cast<float>(h.defocusOffset->getValueAtTime(p_Time));

        // The amounts are the single source of truth; the preset dropdown only
        // ever stamps values into them.
        int bounceType = kBounceNone;
        h.bounceType->getValueAtTime(p_Time, bounceType);

        s.easing = MakeEasing(static_cast<float>(h.easeIn->getValueAtTime(p_Time)),
                              static_cast<float>(h.easeOut->getValueAtTime(p_Time)),
                              static_cast<float>(h.anticipation->getValueAtTime(p_Time)),
                              static_cast<float>(h.overshoot->getValueAtTime(p_Time)),
                              bounceType,
                              static_cast<float>(h.bounceAmount->getValueAtTime(p_Time)),
                              static_cast<float>(h.bounceCount->getValueAtTime(p_Time)),
                              static_cast<float>(h.bounceDamping->getValueAtTime(p_Time)),
                              static_cast<float>(h.bounceStart->getValueAtTime(p_Time)));
    }

    return a;
}

BlurParams MultiTransformPlugin::fetchBlurParams(double p_Time) const
{
    BlurParams b   = BlurParams::Default();
    b.enabled      = _blurEnabled->getValueAtTime(p_Time);
    b.shutterAngle = static_cast<float>(_shutterAngle->getValueAtTime(p_Time));
    b.shutterPhase = static_cast<float>(_shutterPhase->getValueAtTime(p_Time));
    b.samples      = _blurSamples->getValueAtTime(p_Time);
    b.adaptive     = _blurAdaptive->getValueAtTime(p_Time);
    return b;
}

void MultiTransformPlugin::getClipPreferences(OFX::ClipPreferencesSetter& p_ClipPreferences)
{

    // Declare that the output changes over time even though no parameter is
    // animated.
    //
    // The animation here is internal: it is driven by the render time, not by
    // host keyframes. Without this, a host is entirely within its rights to
    // render one frame and reuse it for the whole clip, because as far as it
    // can tell nothing about the effect varies -- and Fusion does exactly that,
    // so playback showed a frozen image while the controls still updated it
    // live. Resolve happened to re-render regardless, which is why this went
    // unnoticed there.
    p_ClipPreferences.setOutputFrameVarying(true);
}

////////////////////////////////////////////////////////////////////////////////
// Presets

mtx::PresetStage MultiTransformPlugin::captureStage(int i) const
{
    const StageParamHandles& h = _stage[i];
    mtx::PresetStage s = mtx::PresetStage::Default();

    s.enabled = h.enabled->getValue();
    h.timingAnchor->getValue(s.anchor);
    s.startFrame = static_cast<float>(h.startFrame->getValue());
    s.endFrame   = static_cast<float>(h.endFrame->getValue());

    // A timeline-anchored stage stores absolute frames, which mean nothing on
    // any other clip. Converting it to its clip-relative equivalent keeps the
    // timing shape and discards only the "pinned to this timeline position"
    // intent, which could not have survived the move anyway.
    if (s.anchor == kAnchorTimeline)
    {
        double clipStart = 0.0, clipLength = 0.0;
        if (mtx::GetClipRange(const_cast<MultiTransformPlugin*>(this), clipStart, clipLength))
        {
            s.startFrame -= static_cast<float>(clipStart);
            s.endFrame   -= static_cast<float>(clipStart);
            s.anchor      = kAnchorClipStart;
        }
    }

    s.scaleFrom = static_cast<float>(h.scaleFrom->getValue());
    s.scaleTo   = static_cast<float>(h.scaleTo->getValue());
    s.rotFrom   = static_cast<float>(h.rotFrom->getValue());
    s.rotTo     = static_cast<float>(h.rotTo->getValue());
    s.linkScale  = h.linkScale->getValue();
    s.scaleYFrom = static_cast<float>(h.scaleYFrom->getValue());
    s.scaleYTo   = static_cast<float>(h.scaleYTo->getValue());
    s.tiltXFrom  = static_cast<float>(h.tiltXFrom->getValue());
    s.tiltXTo    = static_cast<float>(h.tiltXTo->getValue());
    s.swivelYFrom = static_cast<float>(h.swivelYFrom->getValue());
    s.swivelYTo   = static_cast<float>(h.swivelYTo->getValue());
    s.opacityFrom = static_cast<float>(h.opacityFrom->getValue());
    s.opacityTo   = static_cast<float>(h.opacityTo->getValue());
    s.defocusFrom = static_cast<float>(h.defocusFrom->getValue());
    s.defocusTo   = static_cast<float>(h.defocusTo->getValue());

    double x = 0.0, y = 0.0;
    h.posFrom->getValue(x, y); s.posXFrom = static_cast<float>(x); s.posYFrom = static_cast<float>(y);
    h.posTo->getValue(x, y);   s.posXTo   = static_cast<float>(x); s.posYTo   = static_cast<float>(y);
    h.anchor->getValue(x, y);  s.anchorX  = static_cast<float>(x); s.anchorY  = static_cast<float>(y);
    h.pathC1->getValue(x, y);  s.pathC1X  = static_cast<float>(x); s.pathC1Y  = static_cast<float>(y);
    h.pathC2->getValue(x, y);  s.pathC2X  = static_cast<float>(x); s.pathC2Y  = static_cast<float>(y);

    s.offsetPos     = static_cast<float>(h.posOffset->getValue());
    s.offsetScale   = static_cast<float>(h.scaleOffset->getValue());
    s.offsetRot     = static_cast<float>(h.rotOffset->getValue());
    s.offsetTilt    = static_cast<float>(h.tiltOffset->getValue());
    s.offsetSwivel  = static_cast<float>(h.swivelOffset->getValue());
    s.offsetOpacity = static_cast<float>(h.opacityOffset->getValue());
    s.offsetDefocus = static_cast<float>(h.defocusOffset->getValue());

    h.easingPreset->getValue(s.easingPreset);
    s.easeIn        = static_cast<float>(h.easeIn->getValue());
    s.easeOut       = static_cast<float>(h.easeOut->getValue());
    s.anticipation  = static_cast<float>(h.anticipation->getValue());
    s.overshoot     = static_cast<float>(h.overshoot->getValue());
    h.bounceType->getValue(s.bounceType);
    s.bounceAmount  = static_cast<float>(h.bounceAmount->getValue());
    s.bounceCount   = static_cast<float>(h.bounceCount->getValue());
    s.bounceDamping = static_cast<float>(h.bounceDamping->getValue());
    s.bounceStart   = static_cast<float>(h.bounceStart->getValue());
    return s;
}

mtx::PresetData MultiTransformPlugin::capturePreset(bool wholeEffect) const
{
    mtx::PresetData d = mtx::PresetData::Default();
    d.wholeEffect = wholeEffect;

    double clipStart = 0.0, clipLength = 0.0;
    if (mtx::GetClipRange(const_cast<MultiTransformPlugin*>(this), clipStart, clipLength))
        d.sourceClipLength = static_cast<float>(clipLength);

    if (wholeEffect)
    {
        int v = 0;
        _stageCount->getValue(v); d.stageCount = v + 1;
        _filter->getValue(d.filterMode);
        _edge->getValue(d.edgeMode);

        d.blurEnabled  = _blurEnabled->getValue();
        d.shutterAngle = static_cast<float>(_shutterAngle->getValue());
        d.shutterPhase = static_cast<float>(_shutterPhase->getValue());
        d.blurSamples  = _blurSamples->getValue();
        d.blurAdaptive = _blurAdaptive->getValue();

        mtx::BasePose& b = d.base;
        b.scaleX    = static_cast<float>(_baseScale->getValue());
        b.scaleY    = static_cast<float>(_baseScaleY->getValue());
        b.linkScale = _baseLinkScale->getValue();
        b.rot       = static_cast<float>(_baseRot->getValue());
        b.tiltX     = static_cast<float>(_baseTiltX->getValue());
        b.swivelY   = static_cast<float>(_baseSwivelY->getValue());
        b.opacity   = static_cast<float>(_baseOpacity->getValue() * 0.01);
        b.defocus   = static_cast<float>(_baseDefocus->getValue());

        double bx = 0.0, by = 0.0;
        _basePos->getValue(bx, by);    b.posX    = static_cast<float>(bx); b.posY    = static_cast<float>(by);
        _baseAnchor->getValue(bx, by); b.anchorX = static_cast<float>(bx); b.anchorY = static_cast<float>(by);

        for (int i = 0; i < kMaxStages; ++i) d.stages[i] = captureStage(i);
    }
    else
    {
        int active = 0;
        _activeStage->getValue(active);
        if (active < 0) active = 0;
        if (active >= kMaxStages) active = kMaxStages - 1;
        d.stages[0] = captureStage(active);
    }
    return d;
}

void MultiTransformPlugin::applyStage(int i, const mtx::PresetStage& s)
{
    StageParamHandles& h = _stage[i];

    h.enabled->setValue(s.enabled);
    h.timingAnchor->setValue(s.anchor);
    h.startFrame->setValue(s.startFrame);
    h.endFrame->setValue(s.endFrame);

    h.scaleFrom->setValue(s.scaleFrom);
    h.scaleTo->setValue(s.scaleTo);
    h.rotFrom->setValue(s.rotFrom);
    h.rotTo->setValue(s.rotTo);
    h.linkScale->setValue(s.linkScale);
    h.scaleYFrom->setValue(s.scaleYFrom);
    h.scaleYTo->setValue(s.scaleYTo);
    h.tiltXFrom->setValue(s.tiltXFrom);
    h.tiltXTo->setValue(s.tiltXTo);
    h.swivelYFrom->setValue(s.swivelYFrom);
    h.swivelYTo->setValue(s.swivelYTo);
    h.opacityFrom->setValue(s.opacityFrom);
    h.opacityTo->setValue(s.opacityTo);
    h.defocusFrom->setValue(s.defocusFrom);
    h.defocusTo->setValue(s.defocusTo);

    h.posFrom->setValue(s.posXFrom, s.posYFrom);
    h.posTo->setValue(s.posXTo, s.posYTo);
    h.anchor->setValue(s.anchorX, s.anchorY);
    h.pathC1->setValue(s.pathC1X, s.pathC1Y);
    h.pathC2->setValue(s.pathC2X, s.pathC2Y);
    h.posOffset->setValue(s.offsetPos);
    h.scaleOffset->setValue(s.offsetScale);
    h.rotOffset->setValue(s.offsetRot);
    h.tiltOffset->setValue(s.offsetTilt);
    h.swivelOffset->setValue(s.offsetSwivel);
    h.opacityOffset->setValue(s.offsetOpacity);
    h.defocusOffset->setValue(s.offsetDefocus);

    // The amounts are the source of truth for the curve; the dropdown is only a
    // label for them. Both are restored verbatim, which is safe only because
    // changedParam is suppressed -- otherwise setting the dropdown would stamp
    // its canned values straight over the amounts written next.
    h.easingPreset->setValue(s.easingPreset);
    h.easeIn->setValue(s.easeIn);
    h.easeOut->setValue(s.easeOut);
    h.anticipation->setValue(s.anticipation);
    h.overshoot->setValue(s.overshoot);
    h.bounceType->setValue(s.bounceType);
    h.bounceAmount->setValue(s.bounceAmount);
    h.bounceCount->setValue(s.bounceCount);
    h.bounceDamping->setValue(s.bounceDamping);
    h.bounceStart->setValue(s.bounceStart);
}

void MultiTransformPlugin::syncPresetFolderLabel()
{
    if (!_presetFolder) return;

    // Shown resolved rather than as "(default)": the point of the read-out is to
    // answer "where will the dialog open", and a label that says "default" only
    // moves the question along.
    _presetFolder->setValue(mtx::PresetFolder());
}

namespace {

/** @brief The stage clipboard.
 *
 * Deliberately process-global rather than per instance. Copying a stage is at
 * least as useful between two clips as within one -- carrying a move across a
 * cut is the whole reason it exists -- and an instance-local clipboard could
 * only ever paste into the effect it was copied from.
 */
struct StageClipboard
{
    mtx::PresetStage stage;
    bool             valid = false;
};

StageClipboard g_stageClipboard;

} // namespace

void MultiTransformPlugin::copyEffect()
{
    // Exists because Resolve cannot copy a single OFX effect between clips --
    // it is all of them or none. This is the whole node in one press: every
    // stage, the base pose, motion blur and sampling.
    const std::string path = mtx::EffectClipboardPath();
    if (path.empty())
    {
        sendMessage(OFX::Message::eMessageError, "",
                    "Could not locate the application data folder to copy into.");
        return;
    }

    // The same serialisation a preset uses, so the payload is already covered
    // by the preset tests and a copy is readable if it ever needs inspecting.
    mtx::PresetData d = capturePreset(true);
    d.name = "Clipboard";

    std::string error;
    if (!mtx::WriteTextFile(path, mtx::ToJson(d), error))
    {
        sendMessage(OFX::Message::eMessageError, "", "Could not copy the settings:\n" + error);
        return;
    }
}

void MultiTransformPlugin::pasteEffect()
{
    const std::string path = mtx::EffectClipboardPath();

    std::string text, error;
    if (path.empty() || !mtx::ReadTextFile(path, text, error))
    {
        sendMessage(OFX::Message::eMessageError, "",
                    "Nothing has been copied yet.\n\nUse Copy All Settings on another "
                    "Multi Transform first -- on any clip, in any project.");
        return;
    }

    mtx::PresetData d;
    if (!mtx::FromJson(text, d, error))
    {
        sendMessage(OFX::Message::eMessageError, "",
                    "The copied settings could not be read:\n" + error);
        return;
    }

    // Applied exactly as copied, with no rescaling to this clip's length. The
    // anchors already do the right thing -- Clip Start and Clip End are
    // relative, Stretch is proportional, and capturePreset converts a
    // Timeline-anchored stage to clip-relative on the way out. Load from File
    // (Fit to Clip) is there for when the pacing should be rescaled instead.
    d.wholeEffect = true;
    applyPreset(d);

}

int MultiTransformPlugin::activeStageIndex() const
{
    int active = 0;
    _activeStage->getValue(active);
    if (active < 0) return 0;
    if (active >= kMaxStages) return kMaxStages - 1;
    return active;
}

/** Everything here acts on the *active* stage rather than taking a stage index.
 *  That is the stage the gizmo, the timeline lane and the curve editor are
 *  already editing, so "the stage" is never ambiguous while working -- and it is
 *  what let eight buttons collapse into one dropdown, since the per-stage
 *  variants of the end transfers were only ever needed because a push button
 *  cannot ask which stage it means. */
void MultiTransformPlugin::runQuickAction(int action)
{
    switch (action)
    {
        case kQuickCopyFromTo:  transferEnds(activeStageIndex(), 0); break;
        case kQuickCopyToFrom:  transferEnds(activeStageIndex(), 1); break;
        case kQuickSwapEnds:    transferEnds(activeStageIndex(), 2); break;
        case kQuickPunchIn:     punchEndScale(activeStageIndex(),  kPunchStep); break;
        case kQuickPunchOut:    punchEndScale(activeStageIndex(), -kPunchStep); break;
        case kQuickCopyStage:   copyStage();          break;
        case kQuickPasteStage:  pasteStage();         break;
        case kQuickPasteReversed:  pasteOutStage(mtx::kOutReverse);  break;
        case kQuickPasteContinued: pasteOutStage(mtx::kOutContinue); break;
        case kQuickFlatten:     flattenToFirstStage(); break;
        case kQuickCopyEffect:  copyEffect();         break;
        case kQuickPasteEffect: pasteEffect();        break;
        default: break;
    }
}

void MultiTransformPlugin::copyStage()
{
    const int active = activeStageIndex();

    g_stageClipboard.stage = captureStage(active);
    g_stageClipboard.valid = true;

}

void MultiTransformPlugin::pasteStage()
{
    if (!g_stageClipboard.valid)
    {
        sendMessage(OFX::Message::eMessageError, "",
                    "Nothing to paste.\n\nUse Copy Stage first -- on this clip or another one.");
        return;
    }

    const int active = activeStageIndex();

    {
        // Suppressed exactly as a preset load is: applyStage writes the easing
        // dropdown and its four amounts, and letting changedParam run in between
        // would have the dropdown stamp its canned values over them.
        _applyingPreset = true;
        mtx::EditBlock block(this, "Paste Stage");
        applyStage(active, g_stageClipboard.stage);
        _applyingPreset = false;
    }

    updateDuration(active);
    syncStageVisibility();
}

void MultiTransformPlugin::pasteOutStage(mtx::OutStageMode mode)
{
    if (!g_stageClipboard.valid)
    {
        sendMessage(OFX::Message::eMessageError, "",
                    "Nothing to paste.\n\nUse Copy Stage on the intro first -- on this clip or "
                    "another one.");
        return;
    }

    int countIdx = 0;
    _stageCount->getValue(countIdx);
    const int count = countIdx + 1;

    // The out animation belongs in a later stage than the intro: stages
    // compose, and it is built to start where the intro leaves off. Pasted onto
    // the very stage that was copied, it would replace the intro it is meant
    // to follow -- so in that case it goes into a new stage after the last
    // one, which is also the quickest workflow: Copy Stage, then this.
    int target = activeStageIndex();
    if (mtx::SameStage(captureStage(target), g_stageClipboard.stage))
    {
        if (count >= kMaxStages)
        {
            sendMessage(OFX::Message::eMessageError, "",
                        "All four stages are in use.\n\nPick the stage the out animation should "
                        "replace with Active Stage, then paste again.");
            return;
        }
        target = count;
    }

    const mtx::PresetStage out = mtx::MakeOutStage(g_stageClipboard.stage, mode);
    try
    {
        // Suppressed as for Paste Stage: applyStage writes the easing dropdown
        // and its amounts, and changedParam would otherwise stamp the preset's
        // canned values over them. The stage count and selection are written in
        // the same block so one undo takes the whole paste back.
        _applyingPreset = true;
        mtx::EditBlock block(this, mode == mtx::kOutReverse ? "Paste Reversed" : "Paste Continued");
        if (target >= count) _stageCount->setValue(target);   // choice index = count - 1
        applyStage(target, out);
        _activeStage->setValue(target);
        _applyingPreset = false;
    }
    catch (...)
    {
        // Never leave the suppression on: every later change -- tab clicks
        // included -- would be silently ignored for the life of the instance.
        _applyingPreset = false;
        throw;
    }

    updateDuration(target);
    syncStageVisibility();
}

void MultiTransformPlugin::flattenToFirstStage()
{
    // Where the animation has finished: the composed pose there is the one the
    // next clip has to start from if the movement is to continue across a cut.
    double clipStart = 0.0, clipLength = 0.0;
    mtx::GetClipRange(this, clipStart, clipLength);

    const AnimParams a = fetchAnimParams(clipStart);
    const float endT   = AnimationEndTime(a, 0.0f);

    OfxRectD rod = _srcClip ? _srcClip->getRegionOfDefinition(clipStart) : OfxRectD{ 0, 0, 0, 0 };
    float w = static_cast<float>(rod.x2 - rod.x1);
    float h = static_cast<float>(rod.y2 - rod.y1);
    if (!(w > 1.0f) || !(h > 1.0f)) { w = 1920.0f; h = 1080.0f; }

    const FlatPose f = FlattenTransform(a, endT, w, h);

    {
        mtx::EditBlock block(this, "Flatten to Stage 1");
        _applyingPreset = true;

        // The base is folded into the flattened pose, so leaving it set would
        // apply it a second time.
        _baseScale->setValue(1.0);      _baseScaleY->setValue(1.0);
        _baseLinkScale->setValue(true); _basePos->setValue(0.0, 0.0);
        _baseRot->setValue(0.0);        _baseTiltX->setValue(0.0);
        _baseSwivelY->setValue(0.0);    _baseOpacity->setValue(100.0);
        _baseDefocus->setValue(0.0);
        _baseAnchor->setValue(0.5, 0.5);

        // Stage 1 holds the flattened pose at both ends. A hold rather than a
        // move: the next thing the user does is drag the To somewhere, and
        // anything else here would animate away from the pose just inherited.
        mtx::PresetStage s = mtx::PresetStage::Default();
        s.enabled    = true;
        s.anchor     = kAnchorClipStart;
        s.startFrame = 0.0f;
        s.endFrame   = 24.0f;
        s.anchorX    = 0.5f;   s.anchorY  = 0.5f;
        s.linkScale  = false;              // the two axes rarely match after this
        s.scaleFrom  = f.scaleX;  s.scaleTo  = f.scaleX;
        s.scaleYFrom = f.scaleY;  s.scaleYTo = f.scaleY;
        s.rotFrom    = f.rot;     s.rotTo    = f.rot;
        s.posXFrom   = f.posX;    s.posXTo   = f.posX;
        s.posYFrom   = f.posY;    s.posYTo   = f.posY;
        // FlatPose carries opacity as 0..1, the way the renderer uses it, but a
        // PresetStage holds raw parameter values and the Opacity parameter is a
        // percentage. Without this the whole animation flattened to one percent.
        s.opacityFrom = f.opacity * 100.0f; s.opacityTo = f.opacity * 100.0f;
        s.defocusFrom = f.defocus;          s.defocusTo = f.defocus;

        // Tilt and swivel are orthographic scale factors, so the decomposition
        // has already absorbed them into scaleX and scaleY.
        applyStage(0, s);

        // Everything else goes back to neutral and switches off.
        for (int i = 1; i < kMaxStages; ++i)
        {
            mtx::PresetStage blank = mtx::PresetStage::Default();
            blank.enabled = false;
            applyStage(i, blank);
        }
        _stageCount->setValue(0);   // one stage

        _applyingPreset = false;
    }

    for (int i = 0; i < kMaxStages; ++i) updateDuration(i);
    syncStageVisibility();

    // Shear is the one thing a stage cannot express, so if any was dropped the
    // result genuinely does not match what was on screen and saying nothing
    // would be the wrong call.
    if (std::fabs(f.shear) > 0.01f)
    {
        sendMessage(OFX::Message::eMessageWarning, "",
                    "Flattened, but this animation contained shear that a single stage "
                    "cannot represent, so the pose is approximate.\n\n"
                    "Shear comes from scaling one axis after a rotation -- an outer stage "
                    "with Link Scale off above an inner stage that rotates.");
    }
}

void MultiTransformPlugin::saveCurve(int stage)
{
    StageParamHandles& h = _stage[stage];

    std::string raw;
    h.curveName->getValue(raw);

    const std::string name = mtx::SanitiseFileName(raw);
    if (name.empty())
    {
        sendMessage(OFX::Message::eMessageError, "",
                    "Type a name for the curve first.\n\n"
                    "It becomes the file name, so it cannot contain \\ / : * ? \" < > |");
        return;
    }

    mtx::CurvePreset c = mtx::CurvePreset::Default();
    c.name          = name;
    c.easeIn        = static_cast<float>(h.easeIn->getValue());
    c.easeOut       = static_cast<float>(h.easeOut->getValue());
    c.anticipation  = static_cast<float>(h.anticipation->getValue());
    c.overshoot     = static_cast<float>(h.overshoot->getValue());
    h.bounceType->getValue(c.bounceType);
    c.bounceAmount  = static_cast<float>(h.bounceAmount->getValue());
    c.bounceCount   = static_cast<float>(h.bounceCount->getValue());
    c.bounceDamping = static_cast<float>(h.bounceDamping->getValue());
    c.bounceStart   = static_cast<float>(h.bounceStart->getValue());

    const std::string folder = mtx::CurveFolder();
    if (folder.empty())
    {
        sendMessage(OFX::Message::eMessageError, "", "Could not locate the curve folder.");
        return;
    }

    std::string error;
    if (!mtx::WriteTextFile(mtx::JoinPath(folder, name + ".json"), mtx::CurveToJson(c), error))
    {
        sendMessage(OFX::Message::eMessageError, "", "Could not save the curve:\n" + error);
        return;
    }
}

void MultiTransformPlugin::addPreviewGhost(SampleTransforms& st, const AnimParams& a,
                                           double clipTime, float w, float h) const
{
    // Only while a gizmo drag is actually happening. The overlay sets this on
    // pen-down and clears it on pen-up and on every drag-recovery path, and the
    // parameter is not persisted, so a project can never be reopened -- or
    // rendered -- with a ghost still in it.
    bool wanted = false;
    _previewGhost->getValue(wanted);
    if (!wanted) return;

    // The pose the gizmo is dragging, which is the whole point: the viewer is
    // showing the frame the playhead sits on, so without this there is nothing
    // on screen that looks like the pose being edited.
    //
    // Evaluated at the *same* reference the gizmo uses -- the active stage's own
    // start or end frame, or the playhead for the base -- so the ghost lands
    // exactly inside the gizmo's outline rather than near it.
    int active = 0;
    _activeStage->getValue(active);
    if (active < 0) active = 0;
    if (active >= kMaxStages) active = kMaxStages - 1;

    int target = 1;
    _editTarget->getValue(target);   // a handle, never a by-name fetch: see the constructor

    float refTime = static_cast<float>(clipTime);          // 2 == the base pose
    if (target != 2)
    {
        const Stage& s = a.stages[active];
        refTime = ClipTimeFromStageFrame(a, s, target == 1 ? s.endFrame : s.startFrame);
    }

    const Mat3 fwd = EvaluateTransform(a, refTime, w, h);

    // A collapsed pose has no inverse worth sampling through, and Invert falls
    // back to the identity -- which would slap a full-size ghost over the frame.
    // Same trap the edge-on swivel set in BuildSampleTransforms.
    const float area   = w * h;
    const float minDet = area > 1.0f ? 1.0f / area : 1e-6f;
    const float det    = fwd.Determinant();
    if (det > -minDet && det < minDet) return;

    st.hasGhost     = true;
    st.ghostInv     = Invert(fwd);
    st.ghostOpacity = 0.9f;

    // Tinted towards the gizmo's own colour, so which end is being posed reads
    // from the picture as well as from the outline -- and so the preview is
    // never mistaken for the finished frame. Mixed halfway rather than applied
    // straight: a full multiply drowns the image, and the point is to see the
    // picture with a cast over it. Values mirror colours::kGizmo / kGizmoTo /
    // kStage[3] in the overlay, which cannot be included here.
    const float kFrom[3] = { 0.20f, 0.85f, 1.00f };   // cyan
    const float kTo  [3] = { 1.00f, 0.55f, 0.20f };   // orange
    const float kBase[3] = { 0.85f, 0.55f, 1.00f };   // violet

    const float* hue = (target == 2) ? kBase : (target == 1 ? kTo : kFrom);

    constexpr float kMix = 0.5f;
    for (int ch = 0; ch < 3; ++ch)
        st.ghostTint[ch] = 1.0f + (hue[ch] - 1.0f) * kMix;
}

void MultiTransformPlugin::syncPeakToPlayhead(int stageIndex, double absoluteTime)
{
    StageParamHandles& h = _stage[stageIndex];

    const double start = h.startFrame->getValue();
    const double end   = h.endFrame->getValue();
    const double span  = end - start;

    if (std::fabs(span) < 1e-6)
    {
        sendMessage(OFX::Message::eMessageError, "",
                    "This stage has no duration, so it has no moment of peak acceleration "
                    "to sync. Give it a Start and End that differ first.");
        return;
    }

    // The same curve the renderer uses, and the same peak the timeline lane
    // marks with its red tick -- so the frame this snaps to is the frame you
    // can already see.
    int bounceType = kBounceNone;
    h.bounceType->getValue(bounceType);

    const Easing easing = MakeEasing(static_cast<float>(h.easeIn->getValue()),
                                     static_cast<float>(h.easeOut->getValue()),
                                     static_cast<float>(h.anticipation->getValue()),
                                     static_cast<float>(h.overshoot->getValue()),
                                     bounceType,
                                     static_cast<float>(h.bounceAmount->getValue()),
                                     static_cast<float>(h.bounceCount->getValue()),
                                     static_cast<float>(h.bounceDamping->getValue()),
                                     static_cast<float>(h.bounceStart->getValue()));

    // PeakVelocityProgress is a fraction of the stage's *own* span, so it lands
    // in the same units Start and End are written in whatever the anchor is --
    // frames for most, percentages under Stretch.
    const double peak     = start + static_cast<double>(PeakVelocityProgress(easing)) * span;
    const double playhead = playheadInStageFrames(stageIndex, absoluteTime);

    double delta = playhead - peak;

    // Whole frames, except under Stretch where the values are percentages and
    // rounding would be a much coarser move than it looks.
    int anchor = kAnchorClipStart;
    h.timingAnchor->getValue(anchor);
    if (anchor != kAnchorStretch) delta = std::floor(delta + 0.5);

    if (std::fabs(delta) < 1e-9) return;   // already synced; nothing to record

    // Both ends by the same amount: the span is preserved exactly, so the
    // duration, the easing and the shape of the move are all untouched. Only
    // when it happens changes.
    mtx::EditBlock block(this, "Sync Acceleration to Playhead");
    h.startFrame->setValue(start + delta);
    h.endFrame->setValue(end + delta);
}

void MultiTransformPlugin::syncPeakByEasing(int stageIndex, double absoluteTime)
{
    StageParamHandles& h = _stage[stageIndex];

    const double start = h.startFrame->getValue();
    const double end   = h.endFrame->getValue();
    const double span  = end - start;

    if (std::fabs(span) < 1e-6)
    {
        sendMessage(OFX::Message::eMessageError, "",
                    "This stage has no duration, so it has no moment of peak acceleration "
                    "to sync. Give it a Start and End that differ first.");
        return;
    }

    // Where the playhead sits *within* the stage. Unlike the shift button, this
    // one cannot move the stage to reach the playhead, so a playhead outside the
    // stage has no answer at all rather than a poor one.
    const double playhead = playheadInStageFrames(stageIndex, absoluteTime);
    const double target   = (playhead - start) / span;

    if (target < 0.0 || target > 1.0)
    {
        sendMessage(OFX::Message::eMessageError, "",
                    "The playhead is outside this stage, so there is no point on its curve to "
                    "move the acceleration to.\n\nPark the playhead within the stage, or use "
                    "Sync Acceleration to Playhead to slide the stage to the playhead instead.");
        return;
    }

    int bounceType = kBounceNone;
    h.bounceType->getValue(bounceType);

    const Easing current = MakeEasing(static_cast<float>(h.easeIn->getValue()),
                                      static_cast<float>(h.easeOut->getValue()),
                                      static_cast<float>(h.anticipation->getValue()),
                                      static_cast<float>(h.overshoot->getValue()),
                                      bounceType,
                                      static_cast<float>(h.bounceAmount->getValue()),
                                      static_cast<float>(h.bounceCount->getValue()),
                                      static_cast<float>(h.bounceDamping->getValue()),
                                      static_cast<float>(h.bounceStart->getValue()));

    // Both amounts are free to go anywhere, including changing how much easing
    // there is overall. Matching the playhead is the only thing this button is
    // for, so it is not held back by preserving the curve's original softness --
    // and a linear stage is reshaped rather than refused, since "no easing yet"
    // is a starting point and not an obstacle.
    float easeIn = 0.0f, easeOut = 0.0f, achieved = 0.0f;
    SolvePeakEasing(current, static_cast<float>(target), easeIn, easeOut, achieved);

    // No _syncingEasing guard needed: writing these is exactly the case
    // markEasingCustom exists for, and flipping the dropdown to Custom is the
    // correct consequence of hand-shaping the curve.
    mtx::EditBlock block(this, "Sync Acceleration by Easing");
    h.easeIn->setValue(easeIn);
    h.easeOut->setValue(easeOut);
}

void MultiTransformPlugin::transferEnds(int stage, int mode)
{
    StageParamHandles& h = _stage[stage];

    // Every channel that has two ends, listed once. Adding a new animated
    // property means adding it here too, and forgetting shows up immediately as
    // a swap that leaves one channel behind.
    OFX::DoubleParam* pairs[][2] = {
        { h.scaleFrom,   h.scaleTo   },
        { h.scaleYFrom,  h.scaleYTo  },
        { h.rotFrom,     h.rotTo     },
        { h.tiltXFrom,   h.tiltXTo   },
        { h.swivelYFrom, h.swivelYTo },
        { h.opacityFrom, h.opacityTo },
        { h.defocusFrom, h.defocusTo },
    };

    const char* label = (mode == 0) ? "Copy A to B"
                      : (mode == 1) ? "Copy B to A"
                                    : "Swap A and B";
    mtx::EditBlock block(this, label);

    for (auto& p : pairs)
    {
        const double from = p[0]->getValue();
        const double to   = p[1]->getValue();

        if      (mode == 0) p[1]->setValue(from);
        else if (mode == 1) p[0]->setValue(to);
        else                { p[0]->setValue(to); p[1]->setValue(from); }
    }

    // Position is a 2D parameter and so cannot join the list above.
    {
        double fx = 0.0, fy = 0.0, tx = 0.0, ty = 0.0;
        h.posFrom->getValue(fx, fy);
        h.posTo->getValue(tx, ty);

        if      (mode == 0) h.posTo->setValue(fx, fy);
        else if (mode == 1) h.posFrom->setValue(tx, ty);
        else                { h.posFrom->setValue(tx, ty); h.posTo->setValue(fx, fy); }
    }

    // Swapping the ends reverses the route, so the two path handles have to
    // trade places or a bent path would turn inside out. The first handle is an
    // offset from one third along the straight line and the second from two
    // thirds; reversing the line maps each onto the other exactly, so trading
    // them preserves the drawn shape rather than approximating it.
    //
    // A copy is left alone deliberately: it is a change of pose, not of route.
    if (mode == 2)
    {
        double c1x = 0.0, c1y = 0.0, c2x = 0.0, c2y = 0.0;
        h.pathC1->getValue(c1x, c1y);
        h.pathC2->getValue(c2x, c2y);
        h.pathC1->setValue(c2x, c2y);
        h.pathC2->setValue(c1x, c1y);
    }
}

/** Punch In / Punch Out: step the B (end) zoom of a stage, so a push-in or
 *  pull-out can be dialled from the Quick panel by pressing repeatedly rather
 *  than by leaving it for the B tab's Scale slider. See PunchedScale for the
 *  rounding. The overlay's QUICK panel does the same thing itself, in
 *  QuickWidget::penUp, rather than through the quickFromOverlay trigger.
 *
 *  With Link Scale off, Scale Y gets the same step, so the zoom stays a zoom
 *  instead of stretching one axis. */
void MultiTransformPlugin::punchEndScale(int stage, double delta)
{
    StageParamHandles& h = _stage[stage];
    mtx::EditBlock block(this, delta > 0.0 ? "Punch In" : "Punch Out");

    h.scaleTo->setValue(PunchedScale(h.scaleTo->getValue(), delta));

    bool linked = true;
    h.linkScale->getValue(linked);
    if (!linked) h.scaleYTo->setValue(PunchedScale(h.scaleYTo->getValue(), delta));
}

void MultiTransformPlugin::applyPreset(const mtx::PresetData& d)
{
    // One edit block for the whole batch: it is what tells the host an edit
    // happened at all, and it collapses ~100 writes into a single undo step and
    // a single cache invalidation.
    mtx::EditBlock block(this, "Load Multi Transform Preset");

    _applyingPreset = true;

    if (d.wholeEffect)
    {
        _stageCount->setValue(d.stageCount - 1);
        _filter->setValue(d.filterMode);
        _edge->setValue(d.edgeMode);

        _blurEnabled->setValue(d.blurEnabled);
        _shutterAngle->setValue(d.shutterAngle);
        _shutterPhase->setValue(d.shutterPhase);
        _blurSamples->setValue(d.blurSamples);
        _blurAdaptive->setValue(d.blurAdaptive);

        _baseScale->setValue(d.base.scaleX);
        _baseScaleY->setValue(d.base.scaleY);
        _baseLinkScale->setValue(d.base.linkScale);
        _basePos->setValue(d.base.posX, d.base.posY);
        _baseRot->setValue(d.base.rot);
        _baseTiltX->setValue(d.base.tiltX);
        _baseSwivelY->setValue(d.base.swivelY);
        _baseOpacity->setValue(d.base.opacity * 100.0);
        _baseDefocus->setValue(d.base.defocus);
        _baseAnchor->setValue(d.base.anchorX, d.base.anchorY);

        for (int i = 0; i < kMaxStages; ++i) applyStage(i, d.stages[i]);
    }
    else
    {
        int active = 0;
        _activeStage->getValue(active);
        if (active < 0) active = 0;
        if (active >= kMaxStages) active = kMaxStages - 1;
        applyStage(active, d.stages[0]);
    }

    _applyingPreset = false;

    // Derived state, refreshed once rather than on every one of the writes above.
    for (int i = 0; i < kMaxStages; ++i) updateDuration(i);
    syncStageVisibility();
}

bool MultiTransformPlugin::hasHostKeys() const
{
    OFX::ValueParam* const base[] = {
        _baseScale, _baseScaleY, _basePos, _baseRot, _baseTiltX, _baseSwivelY,
        _baseOpacity, _baseDefocus, _baseAnchor,
    };
    for (OFX::ValueParam* p : base)
        if (p && p->getNumKeys() > 0) return true;

    for (int i = 0; i < kMaxStages; ++i)
    {
        const StageParamHandles& h = _stage[i];
        OFX::ValueParam* const stage[] = {
            h.enabled, h.startFrame, h.endFrame,
            h.scaleFrom, h.scaleTo, h.scaleYFrom, h.scaleYTo,
            h.posFrom, h.posTo, h.rotFrom, h.rotTo,
            h.tiltXFrom, h.tiltXTo, h.swivelYFrom, h.swivelYTo,
            h.opacityFrom, h.opacityTo, h.defocusFrom, h.defocusTo,
            h.anchor, h.pathC1, h.pathC2,
        };
        for (OFX::ValueParam* p : stage)
            if (p && p->getNumKeys() > 0) return true;
    }
    return false;
}

void MultiTransformPlugin::savePreset(bool wholeEffect)
{
    std::string path;
    if (!mtx::ChoosePresetToSave(wholeEffect ? "MultiTransform" : "Stage", path)) return;

    mtx::PresetData d = capturePreset(wholeEffect);
    d.name = mtx::StemOf(path);

    std::string error;
    if (!mtx::WriteTextFile(path, mtx::ToJson(d), error))
    {
        sendMessage(OFX::Message::eMessageError, "", "Could not save the preset:\n" + error);
        return;
    }
}

void MultiTransformPlugin::loadPreset(bool fitToClip)
{
    std::string path;
    if (!mtx::ChoosePresetToOpen(path)) return;

    std::string text, error;
    if (!mtx::ReadTextFile(path, text, error))
    {
        sendMessage(OFX::Message::eMessageError, "", "Could not read the preset:\n" + error);
        return;
    }

    mtx::PresetData d;
    if (!mtx::FromJson(text, d, error))
    {
        // Refusing outright beats applying half a preset: a partly-loaded setup
        // is a state that never existed and is hard to spot or undo.
        sendMessage(OFX::Message::eMessageError, "",
                    "This is not a valid Multi Transform preset:\n" + error);
        return;
    }

    if (fitToClip)
    {
        double clipStart = 0.0, clipLength = 0.0;
        if (mtx::GetClipRange(this, clipStart, clipLength))
        {
            mtx::RescaleTiming(d, static_cast<float>(clipLength));
        }
        else
        {
            // Scaling by a guessed ratio would quietly mis-time everything, so
            // say so rather than pretending it worked.
            sendMessage(OFX::Message::eMessageWarning, "",
                        "The clip length is unknown, so the preset was applied "
                        "without rescaling its timing.");
        }
    }

    applyPreset(d);
}

void MultiTransformPlugin::changedClip(const OFX::InstanceChangedArgs& /*p_Args*/,
                                       const std::string& /*p_ClipName*/)
{
    // The clip has just been attached or replaced, so its extent is now
    // knowable and a legacy absolute timing can be rewritten. This is also an
    // instance-changed action, which is where the OFX spec permits parameter
    // edit blocks -- the constructor is not.
    migrateTimingIfNeeded();
}

void MultiTransformPlugin::migrateTimingIfNeeded()
{
    // Convert stage timing from timeline-absolute frames to clip-relative ones,
    // once per effect.
    //
    // Subtracting the clip's *current* start is what makes this lossless: an
    // existing animation carries on playing at exactly the frames it plays at
    // today, and only afterwards gains the ability to travel with the clip. The
    // conversion is guarded by a version parameter that defaults to 0, so a
    // project saved before that parameter existed -- where the host hands back
    // the default -- is correctly recognised as needing it.
    double clipStart = 0.0, clipLength = 0.0;
    if (!mtx::GetClipRange(this, clipStart, clipLength)) return;

    // Only act on a believable clip start.
    //
    // Asked too early -- before the clip is connected -- the host returns a
    // placeholder such as [0, 1999]. That passes the range validation, and a
    // previous version accepted it, converted nothing against a start of zero,
    // and then recorded the migration as complete. The effect locked itself out
    // of ever converting, which is strictly worse than not having tried. Below
    // this threshold there is nothing to convert anyway, since absolute and
    // relative frames coincide when a timeline starts near zero.
    if (clipStart <= 1000.0) return;

    // Nothing to do unless a value actually looks legacy. Checked before
    // opening an edit block so that the common case is completely silent.
    bool any = false;
    for (int i = 0; i < kMaxStages && !any; ++i)
    {
        any = mtx::LooksTimelineAbsolute(_stage[i].startFrame->getValue(), clipStart)
           || mtx::LooksTimelineAbsolute(_stage[i].endFrame->getValue(),   clipStart);
    }
    if (!any) return;

    {
        mtx::EditBlock block(this, "Convert timing to clip-relative");
        for (int i = 0; i < kMaxStages; ++i)
        {
            const double s = _stage[i].startFrame->getValue();
            const double e = _stage[i].endFrame->getValue();

            if (mtx::LooksTimelineAbsolute(s, clipStart))
            {
                _stage[i].startFrame->setValue(s - clipStart);
            }
            if (mtx::LooksTimelineAbsolute(e, clipStart))
            {
                _stage[i].endFrame->setValue(e - clipStart);
            }
        }
    }

    for (int i = 0; i < kMaxStages; ++i) updateDuration(i);
}

bool MultiTransformPlugin::sourceSize(double p_Time, float& outW, float& outH) const
{
    if (!_srcClip) return false;
    const OfxRectD rod = _srcClip->getRegionOfDefinition(p_Time);
    outW = static_cast<float>(rod.x2 - rod.x1);
    outH = static_cast<float>(rod.y2 - rod.y1);
    return outW > 0.0f && outH > 0.0f;
}

void MultiTransformPlugin::syncStageVisibility()
{
    int countIdx = 0;
    _stageCount->getValue(countIdx);
    const int count = countIdx + 1;

    // The base pose has the same link rule as a stage, and this runs from every
    // place that could have changed it.
    bool baseLinked = true;
    _baseLinkScale->getValue(baseLinked);
    _baseScaleY->setIsSecret(_section != kSecBase || baseLinked);

    // The controls that belong to no stage: shown on their own tab only. Only
    // redone when the tab changes -- this function runs on many edits that do
    // not move between tabs.
    if (_section != _appliedSection)
    {
        for (int sec = 0; sec < kSecCount; ++sec)
            for (OFX::Param* p : _sectionParams[sec])
                p->setIsSecret(sec != _section);
        _appliedSection = _section;
    }

    int active = 0;
    _activeStage->getValue(active);

    // Keep the selection inside the stages that actually exist, otherwise
    // reducing Stage Count would leave the Inspector showing nothing.
    if (active >= count)
    {
        active = count - 1;
        _activeStage->setValue(active);
    }
    if (active < 0) active = 0;

    // Only the selected stage is shown. Four stages' worth of controls at once
    // is unreadable, and the Active Stage dropdown (or a click on a timeline
    // lane in the overlay) is a cheaper way to move between them.
    for (int i = 0; i < kMaxStages; ++i)
    {
        const bool hidden = (i != active);
        StageParamHandles& s = _stage[i];

        // A stage that was already hidden and stays hidden is skipped outright.
        //
        // Each pass below is roughly forty setIsSecret calls, every one a round
        // trip into the host, and this function runs whenever the link toggle,
        // the bounce type, the timing anchor or the active stage changes. For a
        // hidden stage every combined rule collapses to "hidden" regardless of
        // what those values are, and its labels are not on screen to be read, so
        // there is nothing a repeat pass could put right.
        //
        // _visibleStage is -1 until the first pass has run, which forces that
        // one to cover all four: every stage is described visible (Fusion
        // cannot un-hide a describe-time secret), so the instance has to do
        // the initial hiding itself. About 3 ms per instance at timeline load,
        // measured, and not on the path of anything interactive.
        if (hidden && _visibleStage >= 0 && i != _visibleStage) continue;

        // Each control shows only for the active stage AND on its own tab.
        const bool offTab  = hidden || _section != kSecStage;
        const bool offA    = hidden || _section != kSecA;
        const bool offB    = hidden || _section != kSecB;
        const bool offEase = hidden || _section != kSecEasing;

        // Stage tab: timing, then the offsets.
        s.enabled->setIsSecret(offTab);
        s.timingAnchor->setIsSecret(offTab);
        s.setStart->setIsSecret(offTab);
        s.setEnd->setIsSecret(offTab);
        s.syncPeak->setIsSecret(offTab);
        s.syncPeakEase->setIsSecret(offTab);
        s.startFrame->setIsSecret(offTab);
        s.endFrame->setIsSecret(offTab);
        s.duration->setIsSecret(offTab);
        s.anchor->setIsSecret(offTab);
        s.linkScale->setIsSecret(offTab);

        s.posOffset->setIsSecret(offTab);
        s.scaleOffset->setIsSecret(offTab);
        s.rotOffset->setIsSecret(offTab);
        s.tiltOffset->setIsSecret(offTab);
        s.swivelOffset->setIsSecret(offTab);
        s.opacityOffset->setIsSecret(offTab);
        s.defocusOffset->setIsSecret(offTab);

        // A and B tabs: one pose each. Scale Y has a second rule -- it shows
        // only while the axes are unlinked -- combined here rather than in a
        // separate pass, which would overwrite this one.
        bool linked = true;
        s.linkScale->getValue(linked);

        s.scaleFrom->setIsSecret(offA);
        s.scaleYFrom->setIsSecret(offA || linked);
        s.posFrom->setIsSecret(offA);
        s.rotFrom->setIsSecret(offA);
        s.tiltXFrom->setIsSecret(offA);
        s.swivelYFrom->setIsSecret(offA);
        s.opacityFrom->setIsSecret(offA);
        s.defocusFrom->setIsSecret(offA);

        s.scaleTo->setIsSecret(offB);
        s.scaleYTo->setIsSecret(offB || linked);
        s.posTo->setIsSecret(offB);
        s.rotTo->setIsSecret(offB);
        s.tiltXTo->setIsSecret(offB);
        s.swivelYTo->setIsSecret(offB);
        s.opacityTo->setIsSecret(offB);
        s.defocusTo->setIsSecret(offB);

        // Easing tab: the curve, its bounce, the curve library and the path.
        s.easingPreset->setIsSecret(offEase);
        s.easeIn->setIsSecret(offEase);
        s.easeOut->setIsSecret(offEase);
        s.anticipation->setIsSecret(offEase);
        s.overshoot->setIsSecret(offEase);
        s.bounceType->setIsSecret(offEase);
        s.curveName->setIsSecret(offEase);
        s.saveCurve->setIsSecret(offEase);

        // The bounce amounts also need a bounce type to be selected.
        int bounceType = kBounceNone;
        s.bounceType->getValue(bounceType);
        const bool bounceHidden = offEase || (bounceType == kBounceNone);
        s.bounceAmount->setIsSecret(bounceHidden);
        s.bounceCount->setIsSecret(bounceHidden);
        s.bounceDamping->setIsSecret(bounceHidden);
        s.bounceStart->setIsSecret(bounceHidden);

        s.pathC1->setIsSecret(offEase);
        s.pathC2->setIsSecret(offEase);
        s.pathReset->setIsSecret(offEase);

        // Under Stretch these fields hold percentages, not frames. Relabelling
        // costs nothing and heads off the obvious misreading -- a "Start Frame"
        // of 50 meaning halfway through the clip rather than frame 50.
        int anchor = kAnchorClipStart;
        s.timingAnchor->getValue(anchor);
        const bool pct = (anchor == kAnchorStretch);

        s.startFrame->setLabel(pct ? "Start (% of clip)"  : "Start Frame");
        s.endFrame->setLabel  (pct ? "End (% of clip)"    : "End Frame");
        s.duration->setLabel  (pct ? "Duration (% of clip)" : "Duration (frames)");
    }

    _visibleStage = active;
}

void MultiTransformPlugin::applyEasingPreset(int stageIndex)
{
    int preset = 0;
    _stage[stageIndex].easingPreset->getValue(preset);
    if (preset == kEasingCustom) return;   // Custom means "leave my values alone"

    const EasingPresetValues v = PresetValues(preset);

    mtx::EditBlock block(this, "Easing Preset");
    _syncingEasing = true;
    _stage[stageIndex].easeIn->setValue(v.easeIn);
    _stage[stageIndex].easeOut->setValue(v.easeOut);
    _stage[stageIndex].anticipation->setValue(v.anticipation);
    _stage[stageIndex].overshoot->setValue(v.overshoot);
    _stage[stageIndex].bounceType->setValue(v.bounceType);
    _stage[stageIndex].bounceAmount->setValue(v.bounceAmount);
    _stage[stageIndex].bounceCount->setValue(v.bounceCount);
    _stage[stageIndex].bounceDamping->setValue(v.bounceDamping);
    _stage[stageIndex].bounceStart->setValue(v.bounceStart);
    _syncingEasing = false;

    // The preset may have switched the bounce type on or off, which changes
    // which bounce controls are relevant.
    syncStageVisibility();
}

void MultiTransformPlugin::markEasingCustom(int stageIndex)
{
    // Hand-adjusting any amount means the curve no longer matches the named
    // preset, so the dropdown must stop claiming that it does.
    if (_syncingEasing) return;

    int preset = 0;
    _stage[stageIndex].easingPreset->getValue(preset);
    if (preset == kEasingCustom) return;

    mtx::EditBlock block(this, "Custom Easing");
    _syncingEasing = true;
    _stage[stageIndex].easingPreset->setValue(kEasingCustom);
    _syncingEasing = false;
}

double MultiTransformPlugin::playheadInStageFrames(int stageIndex, double absoluteTime) const
{
    // Capture the playhead in whatever units this stage's frames are expressed
    // in, so the button reads back the same number the Inspector shows.
    int anchor = kAnchorClipStart;
    _stage[stageIndex].timingAnchor->getValue(anchor);

    if (anchor == kAnchorTimeline) return absoluteTime;

    double clipStart = 0.0, clipLength = 0.0;
    if (!mtx::GetClipRange(const_cast<MultiTransformPlugin*>(this), clipStart, clipLength))
        return absoluteTime;

    // Reuse the engine's own mapping rather than repeating it, so the button
    // can never disagree with what actually renders.
    AnimParams a = AnimParams::Default();
    a.clipStart  = static_cast<float>(clipStart);
    a.clipLength = static_cast<float>(clipLength);
    a.stages[0].anchor = anchor;

    return StageLocalTime(a, a.stages[0], static_cast<float>(absoluteTime - clipStart));
}

void MultiTransformPlugin::updateDuration(int stageIndex, bool editable)
{
    const double start = _stage[stageIndex].startFrame->getValue();
    const double end   = _stage[stageIndex].endFrame->getValue();
    const double want  = end - start;

    // Nothing written unless the value is actually wrong.
    //
    // This matters far more than it looks. The constructor calls this for all
    // four stages, and the constructor runs every time a clip is *selected* in
    // Resolve -- so an unconditional write meant four parameter writes, each
    // inside its own paramEditBegin/End, on every click. That is four undo
    // entries the user never asked for, and four host round trips, for a value
    // that is persisted with the project and therefore already correct.
    //
    if (std::fabs(_stage[stageIndex].duration->getValue() - want) < 1e-9) return;

    // The edit block is conditional for the same reason. A plugin write outside
    // one leaves the host unaware the value changed, so the interactive callers
    // -- changedParam, the timing migration -- still need it. The constructor
    // must not open one: the OFX spec restricts edit blocks to instance-changed
    // and interact actions, and an undo entry created merely by selecting a clip
    // is wrong however cheap it is.
    if (!editable)
    {
        _stage[stageIndex].duration->setValue(want);
        return;
    }

    mtx::EditBlock block(this, "Duration");
    _stage[stageIndex].duration->setValue(want);
}

void MultiTransformPlugin::changedParam(const OFX::InstanceChangedArgs& p_Args,
                                        const std::string& p_ParamName)
{
    // A bulk preset write must not trigger the per-parameter handlers below --
    // several of them would rewrite the very values being restored.
    if (_applyingPreset) return;

    if (p_ParamName == kParamSetFolder)
    {
        std::string picked;
        if (!mtx::ChooseFolder(mtx::PresetFolder(), picked)) return;   // cancelled

        mtx::Settings s = mtx::LoadSettings();
        s.presetFolder  = picked;

        std::string error;
        if (!mtx::SaveSettings(s, error))
        {
            sendMessage(OFX::Message::eMessageError, "",
                        "Could not save the preset folder preference:\n" + error);
            return;
        }

        // The resolved folder is cached for the life of the process, so a
        // preference that has just changed has to say so.
        mtx::InvalidatePresetFolderCache();
        syncPresetFolderLabel();
        return;
    }

    if (p_ParamName == kParamResetFolder)
    {
        mtx::Settings s = mtx::LoadSettings();
        s.presetFolder.clear();   // empty means "the built-in default", not a stored path

        std::string error;
        if (!mtx::SaveSettings(s, error))
        {
            sendMessage(OFX::Message::eMessageError, "",
                        "Could not save the preset folder preference:\n" + error);
            return;
        }

        // The resolved folder is cached for the life of the process, so a
        // preference that has just changed has to say so.
        mtx::InvalidatePresetFolderCache();
        syncPresetFolderLabel();
        return;
    }

    if (p_ParamName == kParamSaveEffect)    { savePreset(true);  return; }
    if (p_ParamName == kParamSaveStage)     { savePreset(false); return; }
    if (p_ParamName == kParamLoadPreset)    { loadPreset(false); return; }
    if (p_ParamName == kParamLoadPresetFit) { loadPreset(true);  return; }
    if (p_ParamName == kParamLoadFromOverlay) { loadPreset(false); return; }

    // Inspector tabs. Picking a tab on one row clears the other, so exactly one
    // tab is ever lit; clearing writes an empty value, which reads back as -1
    // and so lands here again harmlessly. In hosts without button rows the
    // first row is a single Section choice listing every tab.
    if (p_ParamName == kParamTabsMain || p_ParamName == kParamTabsMore)
    {
        int section = -1;
        if (!mtx::TabRowIsButtons(this, kParamTabsMain))
            section = mtx::GetTabRow(this, kParamTabsMain, kTabsAll);
        else if (p_ParamName == kParamTabsMain)
        {
            section = mtx::GetTabRow(this, kParamTabsMain, kTabsMain);
            if (section >= 0) mtx::ClearTabRow(this, kParamTabsMore);
        }
        else
        {
            const int i = mtx::GetTabRow(this, kParamTabsMore, kTabsMore);
            if (i >= 0)
            {
                section = kSecFirstMore + i;
                mtx::ClearTabRow(this, kParamTabsMain);
            }
        }

        if (section >= 0 && section != _section)
        {
            _section = section;
            syncStageVisibility();
        }
        return;
    }

    // The Quick tab: one button per action.
    for (int a = 0; a < kQuickActionCount; ++a)
        if (p_ParamName == QuickButtonParam(a)) { runQuickAction(a); return; }

    // The overlay's QUICK panel lands here: it sets the (hidden) choice to the
    // action and then flips its trigger, so one trigger covers all eight.
    if (p_ParamName == kParamQuickApply || p_ParamName == kParamQuickFromOverlay)
    {
        int action = kQuickCopyFromTo;
        fetchChoiceParam(kParamQuickAction)->getValue(action);
        runQuickAction(action);
        return;
    }

    // The overlay's copies act on whichever stage is active, since that is the
    // stage its timeline lane and gizmo are already editing.
    if (p_ParamName == kParamSyncPeakFromOverlay || p_ParamName == kParamSyncEaseFromOverlay)
    {
        int active = 0;
        _activeStage->getValue(active);
        if (active < 0) active = 0;
        if (active >= kMaxStages) active = kMaxStages - 1;

        if (p_ParamName == kParamSyncPeakFromOverlay) syncPeakToPlayhead(active, p_Args.time);
        else                                          syncPeakByEasing(active, p_Args.time);
        return;
    }

    if (p_ParamName == kParamBaseReset)
    {
        mtx::EditBlock block(this, "Reset Base Transform");
        _baseScale->setValue(1.0);
        _baseScaleY->setValue(1.0);
        _baseLinkScale->setValue(true);
        _basePos->setValue(0.0, 0.0);
        _baseRot->setValue(0.0);
        _baseTiltX->setValue(0.0);
        _baseSwivelY->setValue(0.0);
        _baseOpacity->setValue(100.0);
        _baseDefocus->setValue(0.0);
        _baseAnchor->setValue(0.5, 0.5);
        syncStageVisibility();   // Scale Y goes back into hiding with the link
        return;
    }

    if (p_ParamName == kParamBaseLinkScale)
    {
        // Unlinking starts matched rather than snapping to whatever Scale Y last
        // held, which would look like the image jumped for no reason.
        bool linked = true;
        _baseLinkScale->getValue(linked);
        if (!linked)
        {
            mtx::EditBlock block(this, "Unlink Base Scale");
            _baseScaleY->setValue(_baseScale->getValue());
        }
        syncStageVisibility();
        return;
    }

    // Retry point: if the constructor ran before the clip was connected, the
    // clip extent was unknown and the conversion was deferred. It is a no-op
    // once done.
    migrateTimingIfNeeded();

    // Both the count and the selection change which stage's controls are shown.
    // Active Stage is also written by the overlay's stage tabs and timeline
    // lanes, so this keeps the Inspector following what is clicked in the viewer.
    if (p_ParamName == kParamStageCount || p_ParamName == kParamActiveStage)
    {
        syncStageVisibility();
        return;
    }

    for (int i = 0; i < kMaxStages; ++i)
    {
        if (p_ParamName == StageParam(kParamAnchor2, i))
        {
            // Switching to or from Stretch changes what the frame fields mean,
            // so their labels have to follow.
            syncStageVisibility();
            return;
        }

        // Capturing the playhead is the only way to learn a timeline position:
        // Resolve hands the plugin timeline-absolute times and no usable clip
        // range, so park-and-click beats typing frame numbers.
        // Stored clip-relative, so the captured value keeps meaning the same
        // thing after the clip is moved or trimmed.
        if (p_ParamName == StageParam(kParamSyncPeak, i))
        {
            syncPeakToPlayhead(i, p_Args.time);
            return;
        }
        if (p_ParamName == StageParam(kParamSyncPeakEase, i))
        {
            syncPeakByEasing(i, p_Args.time);
            return;
        }
        if (p_ParamName == StageParam(kParamSetStart, i))
        {
            {
                mtx::EditBlock block(this, "Set Start to Playhead");
                _stage[i].startFrame->setValue(playheadInStageFrames(i, p_Args.time));
            }
            updateDuration(i);
            return;
        }
        if (p_ParamName == StageParam(kParamSetEnd, i))
        {
            {
                mtx::EditBlock block(this, "Set End to Playhead");
                _stage[i].endFrame->setValue(playheadInStageFrames(i, p_Args.time));
            }
            updateDuration(i);
            return;
        }
        if (p_ParamName == StageParam(kParamStartFrame, i) ||
            p_ParamName == StageParam(kParamEndFrame, i))
        {
            updateDuration(i);
            return;
        }
        if (p_ParamName == StageParam(kParamLinkScale, i))
        {
            bool linked = true;
            _stage[i].linkScale->getValue(linked);
            if (!linked)
            {
                // Copy X into Y at both ends, so unlinking is visually a no-op
                // and the split starts from the animation already on screen.
                mtx::EditBlock block(this, "Unlink Scale");
                _stage[i].scaleYFrom->setValue(_stage[i].scaleFrom->getValue());
                _stage[i].scaleYTo  ->setValue(_stage[i].scaleTo->getValue());
            }
            syncStageVisibility();
            return;
        }
        if (p_ParamName == StageParam(kParamSaveCurve, i)) { saveCurve(i); return; }
        if (p_ParamName == StageParam(kParamEasingPreset, i))
        {
            applyEasingPreset(i);
            return;
        }
        if (p_ParamName == StageParam(kParamPathReset, i))
        {
            // Zero offsets restore an exactly straight line, not merely a
            // nearly straight one -- see PathControlPoints.
            mtx::EditBlock block(this, "Straighten Path");
            _stage[i].pathC1->setValue(0.0, 0.0);
            _stage[i].pathC2->setValue(0.0, 0.0);
            return;
        }
        if (p_ParamName == StageParam(kParamBounceType, i))
        {
            markEasingCustom(i);
            syncStageVisibility();   // reveals or hides the bounce amounts
            return;
        }
        if (p_ParamName == StageParam(kParamEaseIn, i)        ||
            p_ParamName == StageParam(kParamEaseOut, i)       ||
            p_ParamName == StageParam(kParamAnticipation, i)  ||
            p_ParamName == StageParam(kParamOvershoot, i)     ||
            p_ParamName == StageParam(kParamBounceAmount, i)  ||
            p_ParamName == StageParam(kParamBounceCount, i)   ||
            p_ParamName == StageParam(kParamBounceDamping, i))
        {
            markEasingCustom(i);
            return;
        }
    }
}

////////////////////////////////////////////////////////////////////////////////
// Render

bool MultiTransformPlugin::isIdentity(const OFX::IsIdentityArguments& p_Args,
                                      OFX::Clip*& p_IdentityClip, double& p_IdentityTime)
{
    if (!_srcClip) return false;

    // Answer for the whole clip, not for this frame.
    //
    // Testing the transform at p_Args.time looks obviously right and is not:
    // outside a stage's range the progress pins to 0 or 1, so the transform
    // collapses to the From or To pose, which is normally the identity. The
    // effect then declares itself a pass-through on exactly the frames outside
    // its own animation. Hosts cache that per frame, so moving the stage's
    // start or end to cover one of those frames left the host still convinced
    // nothing happens there -- edits applied while the playhead sat outside the
    // range appeared to do nothing at all, and only a manual cache purge fixed
    // it. IsNoOp gives the same answer at every time, so there is no stale
    // verdict to get stuck on.
    if (!IsNoOp(fetchAnimParams(p_Args.time))) return false;

    // Neutral at this time is not neutral for the clip when the values are
    // keyframed in the host: a keyed base passing through its rest pose would
    // otherwise be skipped on exactly that frame, and with motion blur on that
    // frame still has movement across its shutter. Checked only once the
    // values already read as a no-op, so animated work never pays for it.
    if (hasHostKeys()) return false;

    p_IdentityClip = _srcClip;
    p_IdentityTime = p_Args.time;
    return true;
}

void MultiTransformPlugin::render(const OFX::RenderArguments& p_Args)
{

    std::unique_ptr<OFX::Image> dst(_dstClip ? _dstClip->fetchImage(p_Args.time) : nullptr);
    std::unique_ptr<OFX::Image> src(_srcClip ? _srcClip->fetchImage(p_Args.time) : nullptr);

    if (!dst)
    {
        OFX::throwSuiteStatusException(kOfxStatFailed);
        return;
    }

    // Only depths declared in describe() may arrive, so this cannot fail on a
    // conforming host -- but writing through an unknown depth would overrun
    // the buffer, so it is refused rather than assumed.
    if (PixelDepthOf(dst->getPixelDepth()) < 0)
    {
        OFX::throwSuiteStatusException(kOfxStatErrImageFormat);
        return;
    }

    int filterIdx = kFilterBilinear;
    int edgeIdx   = kEdgeBlack;
    _filter->getValueAtTime(p_Args.time, filterIdx);
    _edge->getValueAtTime(p_Args.time, edgeIdx);

    // Built once per render, not per pixel: the shutter matrices are identical
    // for every pixel, and re-running the easing solver millions of times would
    // dominate the cost of the blur.
    SampleTransforms st;
    st.count      = 1;
    st.inv[0]     = Mat3::Identity();
    st.opacity[0] = 1.0f;

    // The frame the transform is evaluated in is the *destination's* bounds.
    //
    // It used to be the source's, and on the Edit page that is the same thing.
    // Fusion crops a node's input to its domain of definition, so there the
    // source can be a small rectangle offset inside the frame -- and measured
    // against that, "position 1.0 = one image width" and "anchor 0.5 = the
    // centre" would mean the element's own little box rather than the canvas.
    // The destination is the canvas; the source's origin within it is handed to
    // the sampler so the pixels are still read from where they really are.
    const OfxRectI db = dst->getBounds();
    int srcOriginX = 0, srcOriginY = 0;
    float defocusPx = 0.0f;

    // The overlay takes its frame from here rather than asking the host for a
    // region of definition -- see FrameBounds.h for the crash that made it so.
    publishFrameBounds(db, p_Args.renderScale);

    if (src)
    {
        const OfxRectI sb = src->getBounds();
        srcOriginX = sb.x1 - db.x1;
        srcOriginY = sb.y1 - db.y1;

        // Evaluate in clip time, not timeline time. Stage start/end are frames
        // measured from the clip's first frame, so the animation stays put when
        // the clip is moved or trimmed rather than being anchored to absolute
        // timeline positions that stop meaning anything the moment the edit
        // changes.
        const double clipTime = mtx::ToClipTime(this, p_Args.time);

        const AnimParams anim = fetchAnimParams(p_Args.time);
        const float      w    = static_cast<float>(db.x2 - db.x1);
        const float      h    = static_cast<float>(db.y2 - db.y1);

        const BlurParams blur = fetchBlurParams(p_Args.time);
        const float      ct   = static_cast<float>(clipTime);

        // Parameters keyframed in the host change within the frame, and the
        // snapshot above holds only their frame-centre values -- a hand-
        // keyframed move would render with no blur at all. So when blur is on
        // and something carries keys, the parameters are read at the shutter's
        // open and close, and every sample in between interpolates them.
        //
        // Two host reads, not one per sample: reading the full set at every
        // sample time was thousands of host calls per frame, and Fusion --
        // rendering several frames at once through its own locks -- choked on
        // a simple fade. Across one shutter a keyframe curve is straight to
        // well below a pixel, so the interpolation costs nothing visible.
        // Shutter times are clip-relative, so each maps back to host time by
        // the same offset the frame's own time has. Without keys, or when the
        // keys do not move this frame, the one-snapshot path runs as before.
        const bool blurring = blur.enabled && blur.shutterAngle > 1e-4f && blur.samples > 1;
        bool keyed = false;

        if (blurring && hasHostKeys())
        {
            const float tOpen  = ShutterOpenTime(ct, blur);
            const float tClose = ShutterCloseTime(ct, blur);
            const AnimParams open  = fetchAnimParams(p_Args.time + static_cast<double>(tOpen  - ct));
            const AnimParams close = fetchAnimParams(p_Args.time + static_cast<double>(tClose - ct));
            const float span = tClose - tOpen;
            const auto at = [&open, &close, tOpen, span](float tk) {
                return LerpAnimParams(open, close, span > 1e-6f ? (tk - tOpen) / span : 0.5f);
            };

            if (ParamsMoveAcrossShutter(anim, at, blur, ct, w, h))
            {
                st = BuildSampleTransformsAt(at, blur, ct, w, h);
                keyed = true;
            }
        }

        if (!keyed) st = BuildSampleTransforms(anim, blur, ct, w, h);

        addPreviewGhost(st, anim, clipTime, w, h);

        // The radius is authored in full-resolution pixels; a host rendering
        // at a reduced scale (proxy, playback optimisation) needs it scaled
        // down with everything else, or a proxy frame would look several
        // times blurrier than the full-size one.
        const double rs = p_Args.renderScale.x > 1e-9 ? p_Args.renderScale.x : 1.0;
        defocusPx = EvaluateDefocus(anim, static_cast<float>(clipTime)) * static_cast<float>(rs);
    }

    TransformProcessor processor(*this);
    processor.setDstImg(dst.get());
    processor.setSrcImg(src.get());
    processor.setSrcOrigin(srcOriginX, srcOriginY);
    processor.setGPURenderArgs(p_Args);
    processor.setRenderWindow(p_Args.renderWindow);
    processor.setParams(st,
                        static_cast<FilterMode>(filterIdx),
                        static_cast<EdgeMode>(edgeIdx));
    processor.setDefocus(defocusPx);

    // CUDA and Metal blur inside their own launch; only the CPU path needs the whole-frame
    // detour, because process() would hand it the frame a strip at a time.
    if (mtx::DefocusActive(defocusPx) && !p_Args.isEnabledCudaRender && !p_Args.isEnabledMetalRender)
        processor.processDefocusedCpu();
    else
        processor.process();
}

////////////////////////////////////////////////////////////////////////////////
// Factory

using namespace OFX;

MultiTransformPluginFactory::MultiTransformPluginFactory()
    : OFX::PluginFactoryHelper<MultiTransformPluginFactory>(kPluginIdentifier,
                                                            kPluginVersionMajor,
                                                            kPluginVersionMinor)
{
}

void MultiTransformPluginFactory::describe(OFX::ImageEffectDescriptor& p_Desc)
{

    p_Desc.setLabels(kPluginName, kPluginName, kPluginName);
    p_Desc.setPluginGrouping(kPluginGrouping);
    p_Desc.setPluginDescription(kPluginDescription);

    p_Desc.addSupportedContext(eContextFilter);
    p_Desc.addSupportedContext(eContextGeneral);
    // Every depth the sampler can read and write, so the host keeps a comp at
    // its own depth through this node. Declaring float alone made the host
    // convert an 8-bit Fusion comp to 32-bit from this node onward -- four
    // times the memory traffic for a transform that gains nothing from it. The
    // maths is float internally regardless; depth only decides the load and
    // the store. See PixelDepth in Sampler.h.
    p_Desc.addSupportedBitDepth(eBitDepthUByte);
    p_Desc.addSupportedBitDepth(eBitDepthUShort);
    p_Desc.addSupportedBitDepth(eBitDepthHalf);
    p_Desc.addSupportedBitDepth(eBitDepthFloat);

    p_Desc.setSingleInstance(false);
    p_Desc.setHostFrameThreading(false);
    p_Desc.setSupportsMultiResolution(kSupportsMultiResolution);
    p_Desc.setSupportsTiles(kSupportsTiles);
    p_Desc.setTemporalClipAccess(false);
    p_Desc.setRenderTwiceAlways(false);
    p_Desc.setSupportsMultipleClipPARs(kSupportsMultipleClipPARs);

    // A transform samples from arbitrary source locations, so it is spatially
    // aware and must not be run during LUT generation.
    p_Desc.setNoSpatialAwareness(false);

    // CUDA on Windows, Metal on macOS. Phase 0 measured supportsOpenCLRender = NO
    // on this host (an NVIDIA GPU makes Resolve choose CUDA), so an OpenCL path
    // could not be tested and was dropped rather than shipped unverified. A Mac
    // has no CUDA; Resolve there renders with Metal.
#if defined(__APPLE__)
    p_Desc.setSupportsMetalRender(true);
#else
    p_Desc.setSupportsCudaRender(true);
    p_Desc.setSupportsCudaStream(true);
#endif

    p_Desc.setOverlayInteractDescriptor(new mtx::MultiTransformOverlayDescriptor());
}

namespace {

/** @brief Declare that changing this parameter invalidates the whole cache.
 *
 * The OFX default, kOfxParamInvalidateValueChange, means "invalidate only the
 * range of frames this parameter's keyframe affects". That is the right default
 * for an effect whose parameters are keyframed -- and completely wrong here.
 *
 * Nothing in this plugin is ever keyframed: the parameters are constants that
 * the animation engine interprets against the render time, so *every* parameter
 * affects *every* frame. Without this declaration a host that caches rendered
 * frames has no reason to throw any of them away when a value changes, and
 * keeps replaying stale output until the cache is purged by hand. Resolve is
 * lenient about it; Fusion is not, and it is Fusion that is behaving correctly.
 *
 * Deliberately not applied to parameters that only drive the viewer overlay
 * (Active Stage, Gizmo Edits, Show Curve Editor) -- those change nothing about
 * the rendered image, and purging the cache when a stage tab is clicked would
 * be a needless stall.
 */
template <class T>
T* InvalidatesCache(T* p)
{
    p->setCacheInvalidation(eCacheInvalidateValueAll);
    return p;
}

// --- On NOT hiding stages 2 to 4 at describe time ---------------------------
//
// Every stage parameter is described visible, and the instance hides the
// inactive stages at runtime in syncStageVisibility. There was a version that
// marked stages 2 to 4 secret on the descriptors instead, to spare the
// constructor ~40 setIsSecret calls per stage (about 3 ms per instance at
// timeline load). It broke the Fusion page: Fusion builds its Inspector
// controls only for descriptors that are *not* secret, so when the runtime
// un-hide arrived for a newly selected stage there was nothing to show -- the
// group headers appeared and could not be expanded. Resolve's Edit-page host
// builds every control and toggles visibility, which is why it looked fine
// there.
//
// The 3 ms it saved was never the clip-selection lag it was meant to cure; that
// was measured to be entirely host-side. Runtime hiding is what both hosts
// handle, so that is what this does.

DoubleParamDescriptor* DefineDouble(OFX::ImageEffectDescriptor& desc, PageParamDescriptor* page,
                                    GroupParamDescriptor* parent, const std::string& name,
                                    const std::string& label, const std::string& hint,
                                    double def, double lo, double hi,
                                    double dispLo, double dispHi, double inc)
{
    DoubleParamDescriptor* p = desc.defineDoubleParam(name);
    p->setLabels(label, label, label);
    p->setHint(hint);
    p->setDefault(def);
    p->setRange(lo, hi);
    p->setDisplayRange(dispLo, dispHi);
    p->setIncrement(inc);
    if (parent) p->setParent(*parent);
    page->addChild(*p);
    return InvalidatesCache(p);
}

Double2DParamDescriptor* DefineDouble2D(OFX::ImageEffectDescriptor& desc, PageParamDescriptor* page,
                                        GroupParamDescriptor* parent, const std::string& name,
                                        const std::string& label, const std::string& hint,
                                        double defX, double defY)
{
    Double2DParamDescriptor* p = desc.defineDouble2DParam(name);
    p->setLabels(label, label, label);
    p->setHint(hint);
    p->setDefault(defX, defY);
    p->setRange(-100.0, -100.0, 100.0, 100.0);
    p->setDisplayRange(-2.0, -2.0, 2.0, 2.0);
    p->setIncrement(0.001);
    if (parent) p->setParent(*parent);
    page->addChild(*p);
    return InvalidatesCache(p);
}

// No collapsible groups anywhere. The Inspector's tabs are the sections, and
// Resolve draws a thin separator line for every group even while it is hidden:
// with sections hidden per tab and per stage, those lines piled up as a band of
// stray rules above or below each tab's controls. Every control is therefore a
// plain row, laid out in definition order.

void DefineStage(OFX::ImageEffectDescriptor& desc, PageParamDescriptor* page, int i)
{
    const std::string idx = std::to_string(i + 1);

    // Only one stage is ever visible at a time: the other three stages have
    // every parameter AND every group hidden, so the Inspector shows one
    // stage's five sections rather than twenty.
    //
    // Described visible and hidden at runtime by syncStageVisibility -- NOT
    // marked secret here. Fusion builds Inspector controls only for descriptors
    // that are not secret, so a stage hidden at describe time could never be
    // shown there afterwards. See the note above DefineDouble.

    // --- Timing ---

    BooleanParamDescriptor* en = desc.defineBooleanParam(StageParam(kParamEnabled, i));
    en->setLabels("Enabled", "Enabled", "Enabled");
    en->setHint("Include this stage in the combined transform. Stages COMBINE rather than "
                "replace: two stages each scaling 1.0 to 1.5 give 2.25x overall.");
    en->setDefault(i == 0);
    page->addChild(*en);
    InvalidatesCache(en);

    ChoiceParamDescriptor* anchor = desc.defineChoiceParam(StageParam(kParamAnchor2, i));
    anchor->setLabels("Anchor", "Anchor", "Anchor");
    anchor->setHint("What this stage's Start and End are measured from. Clip Start puts 0 on "
                    "the clip's first frame -- use it for intros. Clip End puts 0 on the LAST "
                    "frame and counts backwards, so an outro written as -20 to 0 always "
                    "finishes exactly on the final frame however the clip is trimmed. Stretch "
                    "treats Start and End as PERCENTAGES of the clip, so 0 to 100 always fills "
                    "the whole clip and the move compresses or expands as the clip is trimmed. "
                    "Timeline uses absolute frames and ignores the clip. Stages choose "
                    "independently, so one effect can hold an intro and an outro at once.");
    anchor->appendOption("Clip Start");
    anchor->appendOption("Clip End");
    anchor->appendOption("Timeline (absolute)");
    anchor->appendOption("Stretch (% of clip)");
    anchor->setDefault(kAnchorClipStart);
    page->addChild(*anchor);
    InvalidatesCache(anchor);

    PushButtonParamDescriptor* setStart = desc.definePushButtonParam(StageParam(kParamSetStart, i));
    setStart->setLabels("Set Start to Playhead", "Set Start", "Set Start to Playhead");
    setStart->setHint("Park the playhead where this stage should begin and click.");
    page->addChild(*setStart);

    PushButtonParamDescriptor* setEnd = desc.definePushButtonParam(StageParam(kParamSetEnd, i));
    setEnd->setLabels("Set End to Playhead", "Set End", "Set End to Playhead");
    setEnd->setHint("Park the playhead where this stage should finish and click.");
    page->addChild(*setEnd);

    PushButtonParamDescriptor* syncPeak = desc.definePushButtonParam(StageParam(kParamSyncPeak, i));
    syncPeak->setLabels("Sync Acceleration to Playhead", "Sync Accel",
                        "Sync Acceleration to Playhead");
    syncPeak->setHint("Slide this stage so the fastest moment of its move lands on the playhead. "
                      "Start and End shift together, so the duration, the easing and every other "
                      "value are untouched -- only when the move happens changes. The moment it "
                      "syncs to is the red tick on the stage's timeline lane in the overlay.");
    page->addChild(*syncPeak);

    PushButtonParamDescriptor* syncEase =
        desc.definePushButtonParam(StageParam(kParamSyncPeakEase, i));
    syncEase->setLabels("Sync Acceleration by Easing", "Sync Accel (Easing)",
                        "Sync Acceleration by Easing");
    syncEase->setHint("Same target as the button above, reached the other way: the stage stays "
                      "exactly where it is and the curve is reshaped instead. Ease In and Ease "
                      "Out are rebalanced against each other -- their total is preserved, so the "
                      "move stays about as soft as it was -- and anticipation, overshoot and "
                      "bounce are left alone. Use this when the timing is locked and only the "
                      "feel may move.");
    page->addChild(*syncEase);

    DefineDouble(desc, page, nullptr, StageParam(kParamStartFrame, i), "Start Frame",
                 "Frames from the START OF THE CLIP, not from the timeline: 0 is the clip's "
                 "first frame. Move or trim the clip and the animation goes with it. "
                 "Staggering is just giving stages different start frames: 0 here and 6 on "
                 "the next stage is a six-frame stagger.",
                 0.0, -100000.0, 1e6, 0.0, 240.0, 1.0);

    DefineDouble(desc, page, nullptr, StageParam(kParamEndFrame, i), "End Frame",
                 "Frames from the start of the clip. Stages may differ in length as well as "
                 "in start time.",
                 24.0, -100000.0, 1e6, 0.0, 240.0, 1.0);

    // Duration is a derived read-out, so it must not claim to invalidate
    // anything: Start and End already do, and this would only purge the cache a
    // second time for a value that changes no pixels.
    DoubleParamDescriptor* dur = DefineDouble(desc, page, nullptr,
                 StageParam(kParamDuration, i), "Duration (frames)",
                 "End Frame minus Start Frame. Calculated automatically -- shown for "
                 "reference, not editable.",
                 24.0, -1e9, 1e9, 0.0, 240.0, 1.0);
    dur->setCacheInvalidation(eCacheInvalidateValueChange);
    dur->setCanUndo(false);           // derived read-out the plugin rewrites

    DefineDouble2D(desc, page, nullptr, StageParam(kParamAnchor, i), "Anchor",
                   "Point that scale and rotation pivot around. 0.5, 0.5 is the image centre. "
                   "Shared by both ends -- a pivot that moved mid-move would make the motion "
                   "impossible to reason about.",
                   0.5, 0.5);

    // Shared by both ends, like the anchor: scale that were linked at one end and
    // split at the other would be two different kinds of animation in one stage.
    BooleanParamDescriptor* link = desc.defineBooleanParam(StageParam(kParamLinkScale, i));
    link->setLabels("Link Scale X/Y", "Link Scale", "Link Scale X/Y");
    link->setHint("Scale both axes together. Turn this off to squash or stretch one axis -- "
                  "Scale Y then appears alongside Scale X at each end.");
    link->setDefault(true);
    page->addChild(*link);
    InvalidatesCache(link);

    // --- Per-channel timing offsets ---
    //
    // Every channel shares the stage's start, end and easing; an offset slides
    // that one channel's copy of the window. Shift, not squeeze: the channel
    // keeps its duration and curve and simply runs later (or earlier, when
    // negative). This is the in-stage version of what stages themselves do for
    // whole properties -- a fade trailing its move no longer costs a second
    // stage of the four.
    {
        // On the Stage tab, after the last Timing control: Resolve lays the
        // panel out in definition order.
        struct OffsetSpec { const char* param; const char* label; const char* what; };
        const OffsetSpec offs[7] = {
            { kParamPosOffset,     "Position Offset", "the move along the motion path" },
            { kParamScaleOffset,   "Scale Offset",    "both scale axes"                },
            { kParamRotOffset,     "Rotation Offset", "the in-plane rotation"          },
            { kParamTiltOffset,    "Tilt Offset",     "the tilt about the X axis"      },
            { kParamSwivelOffset,  "Swivel Offset",   "the swivel about the Y axis"    },
            { kParamOpacityOffset, "Opacity Offset",  "the fade"                       },
            { kParamDefocusOffset, "Blur Offset",     "the blur"                       },
        };

        for (const OffsetSpec& o : offs)
        {
            DefineDouble(desc, page, nullptr, StageParam(o.param, i), o.label,
                         std::string("Delays ") + o.what + " by this many frames against the "
                         "stage's own timing (negative leads). The channel keeps the stage's "
                         "duration and easing -- it just runs shifted, holding its A value "
                         "until its window opens. Under a Stretch anchor this is in percent "
                         "of the clip, like Start and End.",
                         0.0, -100000.0, 100000.0, -48.0, 48.0, 1.0);
        }
    }


    // --- From / To ---
    // Split so a pose reads top to bottom in one block, instead of picking every
    // other row out of an interleaved "Scale From / Scale To / Position From..."
    // list.
    // A and B rather than From and To, throughout the interface.
    //
    // Purely a change of wording: every parameter name, struct field and flag
    // underneath still says From and To, because renaming those would break
    // every saved project and preset for no gain. "From" and "To" read badly
    // aloud and in a sentence -- "copy from to to" -- and as a pair of labels
    // they are lopsided, one three letters and one two. A and B are symmetric,
    // unambiguous and short enough for a 26px overlay button.
    //
    // Each end is a tab of its own, so neither needs a section header.
    struct EndSpec { bool isTo; };
    const EndSpec ends[2] = { { false }, { true } };

    for (const EndSpec& end : ends)
    {

        DefineDouble(desc, page, nullptr,
                     StageParam(end.isTo ? kParamScaleTo : kParamScaleFrom, i), "Scale",
                     "Scale multiplier. Drives both axes while Link Scale X/Y is on; "
                     "the X axis alone once it is off.",
                     1.0, -100.0, 100.0, 0.0, 4.0, 0.01);

        DefineDouble(desc, page, nullptr,
                     StageParam(end.isTo ? kParamScaleYTo : kParamScaleYFrom, i), "Scale Y",
                     "Vertical scale multiplier. Only used when Link Scale X/Y is off.",
                     1.0, -100.0, 100.0, 0.0, 4.0, 0.01);

        DefineDouble2D(desc, page, nullptr,
                       StageParam(end.isTo ? kParamPosTo : kParamPosFrom, i), "Position",
                       "Offset, normalised: 1.0 is one full image width/height.", 0.0, 0.0);

        DefineDouble(desc, page, nullptr,
                     StageParam(end.isTo ? kParamRotTo : kParamRotFrom, i), "Rotation",
                     "Rotation in degrees.", 0.0, -100000.0, 100000.0, -360.0, 360.0, 1.0);

        // Orthographic, not perspective: an axis rotation reads as a squash,
        // because nothing foreshortens and parallel edges stay parallel. Past 90
        // degrees the image mirrors, which is what the back of a card looks like.
        DefineDouble(desc, page, nullptr,
                     StageParam(end.isTo ? kParamTiltXTo : kParamTiltXFrom, i), "Tilt (X axis)",
                     "Pseudo-3D rotation about the horizontal axis, in degrees -- the image "
                     "tips towards or away from you. Orthographic, so it squashes vertically "
                     "rather than converging in perspective. 90 is edge-on and invisible.",
                     0.0, -360.0, 360.0, -180.0, 180.0, 1.0);

        DefineDouble(desc, page, nullptr,
                     StageParam(end.isTo ? kParamSwivelYTo : kParamSwivelYFrom, i), "Swivel (Y axis)",
                     "Pseudo-3D rotation about the vertical axis, in degrees -- a card flip. "
                     "Animate -90 to 0 for a swing-in. 90 is edge-on and invisible; beyond it "
                     "the image mirrors, as the back of a card would.",
                     0.0, -360.0, 360.0, -180.0, 180.0, 1.0);

        DefineDouble(desc, page, nullptr,
                     StageParam(end.isTo ? kParamOpacityTo : kParamOpacityFrom, i), "Opacity",
                     "Fade level as a percentage. Set A to 0 and B to 100 for a fade in, "
                     "or the reverse for a fade out. Opacity animates on this stage's own "
                     "timing and easing, so a fade can be staggered against the movement.",
                     100.0, 0.0, 100.0, 0.0, 100.0, 1.0);

        DefineDouble(desc, page, nullptr,
                     StageParam(end.isTo ? kParamDefocusTo : kParamDefocusFrom, i), "Blur",
                     "Gaussian blur radius in pixels. Set A to 20 and B to 0 to focus in, or "
                     "the reverse to soften out. Stages add their blur together, and it "
                     "animates on this stage's own timing and easing. Applied to the "
                     "transformed image as a whole, after the move -- a defocus, not a "
                     "motion blur.",
                     0.0, 0.0, 2000.0, 0.0, 100.0, 0.5);

    }


    // --- Easing ---

    ChoiceParamDescriptor* ease = desc.defineChoiceParam(StageParam(kParamEasingPreset, i));
    ease->setLabels("Easing", "Easing", "Easing");
    ease->setHint("A starting point. Picking one fills in the four amounts below, which you "
                  "are then free to adjust -- doing so switches this to Custom.");
    ease->appendOption("Linear");
    ease->appendOption("Smooth (Ease In-Out)");
    ease->appendOption("Ease In");
    ease->appendOption("Ease Out");
    ease->appendOption("Overshoot (Back)");
    ease->appendOption("Spring");
    ease->appendOption("Bounce");
    ease->appendOption("Custom");
    ease->setDefault(kEasingSmooth);
    page->addChild(*ease);
    InvalidatesCache(ease);

    // These four are the actual curve, and are always editable -- a preset is a
    // starting point, never a locked choice. Raw bezier handles (X1/Y1/X2/Y2)
    // were unusable as a UI: nobody thinks in terms of "X1 = 0.42".
    DefineDouble(desc, page, nullptr, StageParam(kParamEaseIn, i), "Ease In",
                 "Damping at the start. 0 leaves at full speed; 100 creeps away very "
                 "gradually. Raise this to soften the beginning of the move. Setting both "
                 "Ease In and Ease Out to 100 gives the steepest S-curve available.",
                 42.0, 0.0, 100.0, 0.0, 100.0, 1.0);

    DefineDouble(desc, page, nullptr, StageParam(kParamEaseOut, i), "Ease Out",
                 "Damping at the end. 0 stops dead; 100 glides to a halt. This is the one "
                 "to reach for when a move feels like it arrives too abruptly. Still applies "
                 "when a Bounce is active: it shapes the approach into the landing.",
                 42.0, 0.0, 100.0, 0.0, 100.0, 1.0);

    // Negative values are meaningful and deliberately allowed: they push the
    // curve handle past the opposite rail, which is how the steep, snappy
    // curves are made. Clamping these to positive-only left half the curve
    // space unreachable.
    DefineDouble(desc, page, nullptr, StageParam(kParamAnticipation, i), "Anticipation",
                 "Pulls back before moving, the way a character crouches before jumping. "
                 "0 is off. Negative values do the opposite: the move leaves hard and fast, "
                 "which steepens the start.",
                 0.0, -200.0, 200.0, -100.0, 100.0, 1.0);

    DefineDouble(desc, page, nullptr, StageParam(kParamOvershoot, i), "Overshoot",
                 "Travels past the target and settles back; around 80 gives the classic "
                 "springy 'back' ease. 0 is off. Negative values undershoot instead, "
                 "creeping up to the target from below. This is a single smooth overshoot -- "
                 "for repeated rebounds use Bounce below, which supersedes this.",
                 0.0, -200.0, 200.0, -100.0, 100.0, 1.0);

    // Bounce. A bezier curve is a cubic, so it has at most one overshoot and one
    // undershoot in it -- repeated rebounds are mathematically out of reach for
    // any handle position, and need this separate oscillation instead.
    ChoiceParamDescriptor* bounce = desc.defineChoiceParam(StageParam(kParamBounceType, i));
    bounce->setLabels("Bounce", "Bounce", "Bounce");
    bounce->setHint("Adds repeated rebounds after the move, which the Overshoot handle alone "
                    "cannot do. Spring settles through the target, above then below. Bounce "
                    "rebounds off the target like a ball off a floor, never passing it.");
    bounce->appendOption("None");
    bounce->appendOption("Spring (settles through target)");
    bounce->appendOption("Ball (rebounds off target)");
    bounce->setDefault(kBounceNone);
    InvalidatesCache(bounce);
    page->addChild(*bounce);

    DefineDouble(desc, page, nullptr, StageParam(kParamBounceAmount, i), "Bounce Amount",
                 "How far the first rebound travels, as a fraction of the whole move. 0 is no "
                 "bounce at all. Negative values flip which way it bounces: a spring "
                 "undershoots before it overshoots, and a ball rebounds off the near side of "
                 "the target rather than the far side. Reach for a negative value when the "
                 "bounce is going the wrong way for the move. Either way the move still lands "
                 "exactly on its target value.",
                 35.0, -100.0, 100.0, -100.0, 100.0, 1.0);

    DefineDouble(desc, page, nullptr, StageParam(kParamBounceCount, i), "Bounces",
                 "How many rebounds happen before the move settles. Fractional values are "
                 "allowed and are useful for landing mid-rebound.",
                 3.0, 0.0, 12.0, 1.0, 8.0, 0.5);

    DefineDouble(desc, page, nullptr, StageParam(kParamBounceDamping, i), "Bounce Damping",
                 "How quickly the rebounds shrink. 0 keeps them all the same size, which "
                 "reads as mechanical; higher values decay them away for a natural settle.",
                 45.0, 0.0, 100.0, 0.0, 100.0, 1.0);

    DefineDouble(desc, page, nullptr, StageParam(kParamBounceStart, i), "Bounce Start",
                 "Where in the stage the move lands and the bouncing begins, as a percentage "
                 "of its duration. The easing curve is compressed into the part before this, "
                 "and everything after it is the bounce -- so lower values give a quicker "
                 "arrival and a longer bounce.",
                 55.0, 5.0, 95.0, 5.0, 95.0, 1.0);

    // Saving a curve to the library. A name field and a button rather than a
    // file dialog: the whole point of the library is that curves are picked
    // visually, and making the *saving* half go through Explorer would put the
    // friction straight back.
    StringParamDescriptor* curveName = desc.defineStringParam(StageParam(kParamCurveName, i));
    curveName->setLabels("Curve Name", "Curve Name", "Curve Name");
    curveName->setStringType(eStringTypeSingleLine);
    curveName->setHint("Name to save this stage's easing under. Saving with a name that already "
                       "exists overwrites it.");
    curveName->setDefault("");
    curveName->setIsPersistant(false);   // scratch text, not part of the animation
    page->addChild(*curveName);

    PushButtonParamDescriptor* saveCurve = desc.definePushButtonParam(StageParam(kParamSaveCurve, i));
    saveCurve->setLabels("Save Curve to Library", "Save Curve", "Save Curve to Library");
    saveCurve->setHint("Store this easing in the curve library, where it can be picked by its "
                       "shape from the LIBRARY panel in the viewer overlay.");
    page->addChild(*saveCurve);

    // --- Motion path ---
    // The path belongs to the stage as a whole rather than to either end, since
    // it is the route between them. Last on the Easing tab: easier to drag in
    // the viewer than to type, so the least used.
    DefineDouble2D(desc, page, nullptr, StageParam(kParamPathC1, i), "Path Handle 1",
                   "Bends the first part of the trajectory away from a straight line. Easier "
                   "to drag on screen than to type: enable Open FX Overlay and pull the "
                   "handles on the dotted path. 0,0 is a straight line.",
                   0.0, 0.0);

    DefineDouble2D(desc, page, nullptr, StageParam(kParamPathC2, i), "Path Handle 2",
                   "Bends the second part of the trajectory. 0,0 is a straight line.",
                   0.0, 0.0);

    PushButtonParamDescriptor* pathReset = desc.definePushButtonParam(StageParam(kParamPathReset, i));
    pathReset->setLabels("Straighten Path", "Straighten", "Straighten Path");
    pathReset->setHint("Reset both handles, returning the motion to a straight line.");
    page->addChild(*pathReset);
}

} // namespace

/** @brief Defines all ~198 parameters. Measured at 4.35 ms, and Resolve calls it
 *  exactly once per plugin load rather than once per clip selection -- so the
 *  size of this function is not what makes selecting a clip feel slow. */
void MultiTransformPluginFactory::describeInContext(OFX::ImageEffectDescriptor& p_Desc,
                                                    OFX::ContextEnum /*p_Context*/)
{

    ClipDescriptor* srcClip = p_Desc.defineClip(kOfxImageEffectSimpleSourceClipName);
    srcClip->addSupportedComponent(ePixelComponentRGBA);
    srcClip->setTemporalClipAccess(false);
    srcClip->setSupportsTiles(kSupportsTiles);
    srcClip->setIsMask(false);

    ClipDescriptor* dstClip = p_Desc.defineClip(kOfxImageEffectOutputClipName);
    dstClip->addSupportedComponent(ePixelComponentRGBA);
    dstClip->setSupportsTiles(kSupportsTiles);

    PageParamDescriptor* page = p_Desc.definePageParam("Controls");

    // Overlay state, kept as parameters so it survives save/reload and so the
    // Inspector and the viewer overlay can never disagree about which stage is
    // being edited.
    ChoiceParamDescriptor* active = p_Desc.defineChoiceParam(kParamActiveStage);
    active->setLabels("Active Stage", "Active Stage", "Active Stage");
    active->setHint("Which stage the on-screen gizmo and curve editor act on. Also set by "
                    "clicking a stage tab or timeline lane in the viewer overlay.");
    for (int i = 1; i <= kMaxStages; ++i) active->appendOption("Stage " + std::to_string(i));
    active->setDefault(0);
    page->addChild(*active);

    // --- Root-level controls -------------------------------------------------
    //
    // Above the tabs and always visible: Active Stage, and the preset files,
    // reached constantly while working. Every other control lives on a tab.
    //
    // Ungrouped controls must all be defined BEFORE the first group. Resolve
    // lays the panel out in definition order, and ungrouped parameters that sit
    // between two groups get scattered -- that is how the preset buttons once
    // ended up split between the top and the bottom of the panel.
    //
    // Quick Control's dropdown and Apply are no longer shown (the Quick tab has
    // a button per action) but stay defined: the overlay's QUICK panel writes
    // the dropdown and then flips a trigger, see kParamQuickAction.
    ChoiceParamDescriptor* quick = p_Desc.defineChoiceParam(kParamQuickAction);
    quick->setLabels("Quick Control", "Quick", "Quick Control");
    quick->setHint("One-shot actions on the active stage or the whole effect. Choose one, then "
                   "press Apply. Nothing happens until Apply is pressed.");
    for (int a = 0; a < kQuickActionCount; ++a) quick->appendOption(QuickActionLabel(a));
    quick->setDefault(kQuickCopyFromTo);
    quick->setAnimates(false);
    quick->setIsSecret(true);   // the Quick tab has a button per action; kept for the overlay
    page->addChild(*quick);

    PushButtonParamDescriptor* quickApply = p_Desc.definePushButtonParam(kParamQuickApply);
    quickApply->setLabels("Apply", "Apply", "Apply");
    quickApply->setHint("Run the chosen Quick Control action.\n\n"
                        "Copy/Swap A and B move poses between the two ends of the active "
                        "stage. Copy/Paste Stage move a whole stage -- pose, timing, easing and "
                        "path -- through a clipboard shared by every instance of this effect. "
                        "Copy/Paste All Settings move the entire effect, which is otherwise "
                        "impossible because Resolve can only copy all of a clip's effects or "
                        "none of them. Flatten collapses the finished animation into a single "
                        "held pose in Stage 1 and clears the rest, for continuing a move across "
                        "a cut.");
    quickApply->setIsSecret(true);
    page->addChild(*quickApply);

    // Overlay triggers. Hidden and not persisted -- these are messages, not
    // settings. See kParamLoadFromOverlay for why a boolean and not a button.
    const char* const kTriggers[3] = { kParamQuickFromOverlay,
                                       kParamSyncPeakFromOverlay, kParamSyncEaseFromOverlay };
    for (const char* name : kTriggers)
    {
        BooleanParamDescriptor* t = p_Desc.defineBooleanParam(name);
        t->setDefault(false);
        t->setIsSecret(true);
        t->setIsPersistant(false);
        // Out of the undo history: these are messages, and a message replayed
        // by undo is an action the user did not take. Undoing in Fusion was
        // re-firing them -- sync jumps, and the preset dialog opening itself.
        t->setCanUndo(false);
        page->addChild(*t);
    }
    PushButtonParamDescriptor* saveEffect = p_Desc.definePushButtonParam(kParamSaveEffect);
    saveEffect->setLabels("Save Preset to File...", "Save Preset", "Save Preset to File...");
    saveEffect->setHint("Write every stage, plus motion blur and sampling, to a JSON file.");
    page->addChild(*saveEffect);

    PushButtonParamDescriptor* saveStage = p_Desc.definePushButtonParam(kParamSaveStage);
    saveStage->setLabels("Save Active Stage to File...", "Save Stage",
                         "Save Active Stage to File...");
    saveStage->setHint("Write only the active stage, for building a library of reusable pieces "
                       "such as a punch in or a fade out.");
    page->addChild(*saveStage);

    PushButtonParamDescriptor* loadPreset = p_Desc.definePushButtonParam(kParamLoadPreset);
    loadPreset->setLabels("Load Preset from File...", "Load Preset", "Load Preset from File...");
    loadPreset->setHint("Apply a preset exactly as it was saved. Loads everything: all stages, "
                        "motion blur and sampling. A stage preset loads into the active stage.");
    page->addChild(*loadPreset);

    // Invisible: the overlay's LOAD button writes to it, and nothing else ever
    // should. See kParamLoadFromOverlay.
    BooleanParamDescriptor* overlayLoad = p_Desc.defineBooleanParam(kParamLoadFromOverlay);
    overlayLoad->setDefault(false);
    overlayLoad->setIsSecret(true);
    overlayLoad->setIsPersistant(false);
    overlayLoad->setCanUndo(false);   // undo must not re-open the load dialog
    page->addChild(*overlayLoad);

    PushButtonParamDescriptor* loadFit = p_Desc.definePushButtonParam(kParamLoadPresetFit);
    loadFit->setLabels("Load from File (Fit to Clip)...", "Load (Fit)",
                       "Load from File (Fit to Clip)...");
    loadFit->setHint("Loads exactly the same settings as Load Preset from File, with one "
                     "difference: frame-based Start and End values are rescaled to this clip's "
                     "length so the pacing is preserved. Stages anchored to Stretch are already "
                     "proportional and are left untouched.");
    page->addChild(*loadFit);



    // --- Tabs ------------------------------------------------------------------
    //
    // Two rows of tab buttons in Resolve (nine 56 px buttons do not fit one row
    // of the Inspector), a single Section dropdown anywhere else. Picking a tab
    // shows that section and hides every other; see syncStageVisibility.
    mtx::DefineTabBar(p_Desc, page,
                      { { kParamTabsMain, &kTabsMain }, { kParamTabsMore, &kTabsMore } },
                      "Show one part of the effect's controls at a time.");

    // Ungrouped, so defined before the first group; shown on the Stage tab only.
    ChoiceParamDescriptor* count = p_Desc.defineChoiceParam(kParamStageCount);
    count->setLabels("Stage Count", "Stage Count", "Stage Count");
    count->setHint("How many transform stages to use. Each stage is a full transform with "
                   "its own start and end frame; surplus stages are hidden.");
    for (int i = 1; i <= kMaxStages; ++i) count->appendOption(std::to_string(i));
    count->setDefault(0);   // one stage
    InvalidatesCache(count);
    page->addChild(*count);


    // --- Quick tab ---------------------------------------------------------------
    {
        static const char* const kQuickHints[kQuickActionCount] = {
            "Copy the active stage's A pose onto its B pose.",
            "Copy the active stage's B pose onto its A pose.",
            "Swap the active stage's A and B poses.",
            "Zoom the active stage's B pose in by 0.1 -- 1.0 becomes 1.1, then 1.2 -- for "
            "building a push-in without leaving this tab. Each press is its own undo step.",
            "Zoom the active stage's B pose out by 0.1, down to 0.1 at the least.",
            "Copy the whole active stage -- poses, timing, easing and path -- to a clipboard "
            "shared by every instance of this effect.",
            "Replace the active stage with the copied one.",
            "Paste the copied stage as an out animation that plays it backwards: from where it "
            "ended back to where it started, ending on the clip's last frame, with its curve "
            "reversed too. Pasted onto the stage it was copied from, it goes into a new stage "
            "after the last one instead of replacing it.",
            "Paste the copied stage as an out animation that carries its move on -- the same "
            "distance, turn and zoom again, out the way it came in -- ending on the clip's last "
            "frame. A fade-in becomes a fade-out, and the curve is reversed. Pasted onto the "
            "stage it was copied from, it goes into a new stage after the last one.",
            "Collapse the finished animation into a single held pose in Stage 1 and clear the "
            "rest, for continuing a move across a cut. Undo restores it.",
            "Copy every setting of this effect, to paste onto another clip. Resolve itself can "
            "only copy all of a clip's effects or none of them.",
            "Replace every setting of this effect with the copied ones.",
        };
        for (int a = 0; a < kQuickActionCount; ++a)
        {
            PushButtonParamDescriptor* b = p_Desc.definePushButtonParam(QuickButtonParam(a));
            b->setLabels(QuickActionLabel(a), QuickActionLabel(a), QuickActionLabel(a));
            b->setHint(kQuickHints[a]);
            page->addChild(*b);
        }
    }


    ChoiceParamDescriptor* target = p_Desc.defineChoiceParam(kParamEditTarget);
    target->setLabels("Gizmo Edits", "Gizmo Edits", "Gizmo Edits");
    target->setHint("What the on-screen gizmo poses: the start or the end of the active stage, or "
                    "the Base Transform. Also set by the A / B / BASE buttons in the overlay.");
    target->appendOption("A (start)");
    target->appendOption("B (end)");
    target->appendOption("Base Transform");
    target->setDefault(1);
    page->addChild(*target);

    BooleanParamDescriptor* showCurve = p_Desc.defineBooleanParam(kParamShowCurve);
    showCurve->setLabels("Show Curve Editor", "Curve Editor", "Show Curve Editor");
    showCurve->setHint("Draw the easing curve panel in the viewer overlay. Turn it off when it "
                       "sits over something you are trying to drag -- it covers the top-right "
                       "of the image and takes clicks before the motion path does. Also "
                       "toggled by the CURVE button in the overlay.");
    // Off by default now: the overlay opens as gizmo + timeline + toolbar, and
    // every other panel is switched on when it is wanted.
    showCurve->setDefault(false);
    page->addChild(*showCurve);

    // Each panel switches independently, so the overlay can be pared back to
    // what a given edit actually needs. All five have a button in the overlay's
    // upper toolbar row; they are here so the state is visible and saved with
    // the project.
    BooleanParamDescriptor* dragPreview = p_Desc.defineBooleanParam(kParamDragPreview);
    dragPreview->setLabels("Preview While Dragging", "Drag Preview", "Preview While Dragging");
    dragPreview->setHint("While a gizmo is being dragged, show the picture at the pose being "
                         "dragged instead of the frame under the playhead, tinted towards the "
                         "gizmo's colour. Turn it off for moves where it says little -- a "
                         "straight zoom, say, where the outline already tells you enough. Also "
                         "toggled by the GHOST button in the overlay.");
    dragPreview->setDefault(true);
    page->addChild(*dragPreview);

    // Momentary drag state, not a setting: hidden, and never written to the
    // project so a ghost cannot reappear on reload or leak into a render.
    BooleanParamDescriptor* ghost = p_Desc.defineBooleanParam(kParamPreviewGhost);
    ghost->setDefault(false);
    ghost->setIsSecret(true);
    ghost->setIsPersistant(false);
    ghost->setCanUndo(false);         // momentary drag state, not an edit
    InvalidatesCache(ghost);
    page->addChild(*ghost);

    BooleanParamDescriptor* showTimeline = p_Desc.defineBooleanParam(kParamShowTimeline);
    showTimeline->setLabels("Show Timeline", "Timeline", "Show Timeline");
    showTimeline->setHint("Draw the stage timing lanes along the bottom of the viewer. Also "
                          "toggled by the TIME button in the overlay.");
    showTimeline->setDefault(true);
    page->addChild(*showTimeline);

    BooleanParamDescriptor* showPath = p_Desc.defineBooleanParam(kParamShowPath);
    showPath->setLabels("Show Motion Path", "Motion Path", "Show Motion Path");
    showPath->setHint("Draw the route the active stage travels, with handles to bend it. Also "
                      "toggled by the PATH button in the overlay.");
    showPath->setDefault(false);
    page->addChild(*showPath);

    BooleanParamDescriptor* showOpacity = p_Desc.defineBooleanParam(kParamShowOpacity);
    showOpacity->setLabels("Show Opacity Slider", "Opacity Slider", "Show Opacity Slider");
    showOpacity->setHint("Draw the opacity slider down the left edge of the viewer. Also toggled "
                         "by the OPAC button in the overlay.");
    showOpacity->setDefault(false);
    page->addChild(*showOpacity);

    BooleanParamDescriptor* showDefocus = p_Desc.defineBooleanParam(kParamShowDefocus);
    showDefocus->setLabels("Show Blur Slider", "Blur Slider", "Show Blur Slider");
    showDefocus->setHint("Draw the blur slider down the left edge of the viewer, beside the "
                         "opacity slider. Also toggled by the BLUR button in the overlay.");
    showDefocus->setDefault(false);
    page->addChild(*showDefocus);

    ChoiceParamDescriptor* backdrop = p_Desc.defineChoiceParam(kParamViewerBackdrop);
    backdrop->setLabels("Picture Backdrop", "Backdrop", "Picture Backdrop");
    backdrop->setHint("Veil the picture while you work, so the overlay reads on any shot: "
                      "Darken for bright footage, Brighten for very dark footage. Drawn by the "
                      "viewer overlay only -- it is never rendered, so it cannot end up in an "
                      "export.");
    backdrop->appendOption("Off");
    backdrop->appendOption("Darken Picture");
    backdrop->appendOption("Brighten Picture");
    backdrop->setDefault(kBackdropOff);
    backdrop->setAnimates(false);
    backdrop->setEvaluateOnChange(false);   // the picture does not change; only the overlay
    page->addChild(*backdrop);

    BooleanParamDescriptor* showLib = p_Desc.defineBooleanParam(kParamShowLibrary);
    showLib->setLabels("Show Curve Library", "Curve Library", "Show Curve Library");
    showLib->setHint("Draw the saved-curve picker in the viewer overlay. Also toggled by the "
                     "LIBRARY button there. Clicking a curve applies it to the active stage.");
    showLib->setDefault(false);
    page->addChild(*showLib);

    // Hidden and not persisted, unlike the panel toggles above. It has a button
    // of its own on the overlay and no reason to be reachable from here, and an
    // open panel is a momentary state rather than a setting worth saving.
    BooleanParamDescriptor* showQuick = p_Desc.defineBooleanParam(kParamShowQuick);
    showQuick->setDefault(false);
    showQuick->setIsSecret(true);
    showQuick->setIsPersistant(false);
    page->addChild(*showQuick);

    // --- Base transform ---
    //
    // A resting pose applied underneath the animation, so a layer can simply sit
    // somewhere at some size without spending a whole stage on a From == To pair.
    // It composes innermost, which keeps each stage's translation measured in
    // frame widths rather than in base-scaled widths.

    BooleanParamDescriptor* baseLink = p_Desc.defineBooleanParam(kParamBaseLinkScale);
    baseLink->setLabels("Link Scale X/Y", "Link Scale", "Link Scale X/Y");
    baseLink->setHint("Scale both axes together. Turn this off to squash or stretch the "
                      "resting pose on one axis.");
    baseLink->setDefault(true);
    page->addChild(*baseLink);
    InvalidatesCache(baseLink);

    DefineDouble(p_Desc, page, nullptr, kParamBaseScale, "Scale",
                 "Resting scale. Drives both axes while Link Scale X/Y is on; the X axis "
                 "alone once it is off. The animation multiplies on top of this.",
                 1.0, -100.0, 100.0, 0.0, 4.0, 0.01);

    DefineDouble(p_Desc, page, nullptr, kParamBaseScaleY, "Scale Y",
                 "Resting vertical scale. Only used when Link Scale X/Y is off.",
                 1.0, -100.0, 100.0, 0.0, 4.0, 0.01);

    DefineDouble2D(p_Desc, page, nullptr, kParamBasePos, "Position",
                   "Resting offset, normalised: 1.0 is one full image width/height. Stage "
                   "movement is added on top, in the same units.", 0.0, 0.0);

    DefineDouble(p_Desc, page, nullptr, kParamBaseRot, "Rotation",
                 "Resting rotation in degrees.", 0.0, -100000.0, 100000.0, -360.0, 360.0, 1.0);

    DefineDouble(p_Desc, page, nullptr, kParamBaseTiltX, "Tilt (X axis)",
                 "Resting pseudo-3D rotation about the horizontal axis. Orthographic, so it "
                 "squashes vertically rather than converging in perspective.",
                 0.0, -360.0, 360.0, -180.0, 180.0, 1.0);

    DefineDouble(p_Desc, page, nullptr, kParamBaseSwivelY, "Swivel (Y axis)",
                 "Resting pseudo-3D rotation about the vertical axis -- a held card flip.",
                 0.0, -360.0, 360.0, -180.0, 180.0, 1.0);

    DefineDouble(p_Desc, page, nullptr, kParamBaseOpacity, "Opacity",
                 "Resting opacity as a percentage. Multiplies with each stage's fade, so a "
                 "base of 50 and a stage fading 0 to 100 ends at 50.",
                 100.0, 0.0, 100.0, 0.0, 100.0, 1.0);

    DefineDouble(p_Desc, page, nullptr, kParamBaseDefocus, "Blur",
                 "Resting Gaussian blur radius in pixels. Adds to each stage's blur, so a "
                 "base of 4 keeps a constant softness under the animation.",
                 0.0, 0.0, 2000.0, 0.0, 100.0, 0.5);

    DefineDouble2D(p_Desc, page, nullptr, kParamBaseAnchor, "Anchor",
                   "Point the resting scale and rotation pivot around. 0.5, 0.5 is the image "
                   "centre.", 0.5, 0.5);

    PushButtonParamDescriptor* baseReset = p_Desc.definePushButtonParam(kParamBaseReset);
    baseReset->setLabels("Reset Base Transform", "Reset Base", "Reset Base Transform");
    baseReset->setHint("Return the resting pose to neutral, leaving the animation alone.");
    page->addChild(*baseReset);

    // --- Stages ---
    for (int i = 0; i < kMaxStages; ++i) DefineStage(p_Desc, page, i);

    // --- Presets tab: the preset folder ---


    // The folder those four dialogs open in. A preference, not a parameter:
    // it is stored per user in settings.json rather than in the project, so it
    // applies to every instance of the effect on this machine and does not
    // travel with a timeline sent to someone else.
    StringParamDescriptor* folder = p_Desc.defineStringParam(kParamPresetFolder);
    folder->setCanUndo(false);        // read-out the plugin refreshes itself
    folder->setLabels("Preset Folder", "Folder", "Preset Folder");

    // A single-line field, greyed out -- deliberately not eStringTypeLabel.
    // That is the same type the old section dividers used, and it is why they
    // were invisible in Resolve: the text lives in the parameter's value, and
    // Resolve appears to draw only the label. A real text field shows its
    // contents, which for a path read-out is the entire point.
    folder->setStringType(eStringTypeSingleLine);
    folder->setHint("Where the four buttons above open. Shared by every instance of this "
                    "effect, and remembered between sessions.");
    folder->setEnabled(false);
    folder->setIsPersistant(false);   // read back from preferences, never from the project
    page->addChild(*folder);

    PushButtonParamDescriptor* setFolder = p_Desc.definePushButtonParam(kParamSetFolder);
    setFolder->setLabels("Set Preset Folder...", "Set Folder", "Set Preset Folder...");
    setFolder->setHint("Choose where presets are kept. Applies to every instance of this effect "
                       "and is remembered between sessions.");
    page->addChild(*setFolder);

    PushButtonParamDescriptor* resetFolder = p_Desc.definePushButtonParam(kParamResetFolder);
    resetFolder->setLabels("Use Default Folder", "Default Folder", "Use Default Folder");
    resetFolder->setHint("Go back to MultiTransform/Presets in Documents. Nothing is moved or "
                         "deleted -- only where the dialogs open changes.");
    page->addChild(*resetFolder);


    // --- Motion blur ---
    // Blur generated from the animation itself. Because the plugin owns its
    // animation it can evaluate the transform between frames, so this is a true
    // analytic blur rather than a blend of neighbouring frames.
    BooleanParamDescriptor* blurOn = p_Desc.defineBooleanParam(kParamBlurEnabled);
    blurOn->setLabels("Enable Motion Blur", "Motion Blur", "Enable Motion Blur");
    blurOn->setDefault(false);
    InvalidatesCache(blurOn);
    page->addChild(*blurOn);

    DefineDouble(p_Desc, page, nullptr, kParamShutterAngle, "Shutter Angle",
                 "How much of each frame the shutter is open for. 180 is the film "
                 "convention; 360 blurs across a whole frame; 0 disables the blur.",
                 180.0, 0.0, 720.0, 0.0, 360.0, 5.0);

    DefineDouble(p_Desc, page, nullptr, kParamShutterPhase, "Shutter Phase",
                 "Shifts the shutter interval relative to the frame. 0 centres it; "
                 "negative values bias the blur towards where the image came from.",
                 0.0, -360.0, 360.0, -180.0, 180.0, 5.0);

    IntParamDescriptor* samples = p_Desc.defineIntParam(kParamBlurSamples);
    samples->setLabels("Samples", "Samples", "Samples");
    samples->setHint("Number of shutter samples. More is smoother but slower; with Adaptive "
                     "Samples on this acts as an upper bound rather than a fixed cost.");
    samples->setDefault(16);
    InvalidatesCache(samples);
    samples->setRange(1, mtx::kMaxBlurSamples);
    samples->setDisplayRange(1, mtx::kMaxBlurSamples);
    page->addChild(*samples);

    BooleanParamDescriptor* adaptive = p_Desc.defineBooleanParam(kParamBlurAdaptive);
    adaptive->setLabels("Adaptive Samples", "Adaptive", "Adaptive Samples");
    adaptive->setHint("Scale the sample count with how far the image actually moves, so "
                      "slow or static frames cost almost nothing while fast ones stay "
                      "smooth. Turn off only if you need a fixed, predictable cost.");
    adaptive->setDefault(true);
    InvalidatesCache(adaptive);
    page->addChild(*adaptive);

    // --- Sampling ---
    ChoiceParamDescriptor* filter = p_Desc.defineChoiceParam(kParamFilter);
    filter->setLabels("Filtering", "Filtering", "Filtering");
    filter->appendOption("Nearest");
    filter->appendOption("Bilinear");
    filter->setDefault(kFilterBilinear);
    InvalidatesCache(filter);
    page->addChild(*filter);

    ChoiceParamDescriptor* edge = p_Desc.defineChoiceParam(kParamEdge);
    edge->setLabels("Edges", "Edges", "Edges");
    edge->setHint("What to show where the transformed image no longer covers the frame.");
    edge->appendOption("Transparent");
    edge->appendOption("Clamp");
    edge->appendOption("Mirror");
    edge->setDefault(kEdgeBlack);
    InvalidatesCache(edge);
    page->addChild(*edge);
}

ImageEffect* MultiTransformPluginFactory::createInstance(OfxImageEffectHandle p_Handle,
                                                         ContextEnum /*p_Context*/)
{
    return new MultiTransformPlugin(p_Handle);
}

void OFX::Plugin::getPluginIDs(PluginFactoryArray& p_FactoryArray)
{
    static MultiTransformPluginFactory multiTransformPlugin;
    p_FactoryArray.push_back(&multiTransformPlugin);
}
