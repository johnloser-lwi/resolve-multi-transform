// Unit tests for preset serialisation and timing rescale.
//
// These matter more than most: a preset that half-loads or mis-scales leaves a
// setup in a state that never existed, which is harder to spot and harder to
// undo than an outright failure.

#include "Preset.h"
#include "ParamNames.h"
#include "CurvePreset.h"
#include "Settings.h"

#include <cmath>
#include <cstdio>
#include <string>

using namespace mtx;

static int g_failures = 0;
static int g_checks   = 0;

static void Check(bool cond, const std::string& what)
{
    ++g_checks;
    if (!cond) { ++g_failures; std::printf("  FAIL: %s\n", what.c_str()); }
}

static void CheckNear(double actual, double expected, double tol, const std::string& what)
{
    ++g_checks;
    if (!(std::fabs(actual - expected) <= tol))
    {
        ++g_failures;
        std::printf("  FAIL: %s (got %.6f, expected %.6f)\n", what.c_str(), actual, expected);
    }
}

////////////////////////////////////////////////////////////////////////////////

/** A preset with every field set to something distinctive, so a value that is
 *  dropped or swapped in transit shows up rather than matching by luck. */
static PresetData BusyPreset()
{
    PresetData d = PresetData::Default();
    d.name             = "Push In / Fade Out";
    d.wholeEffect      = true;
    d.sourceClipLength = 155.0f;
    d.stageCount       = 4;
    d.filterMode       = 0;
    d.edgeMode         = 2;
    d.blurEnabled      = true;
    d.shutterAngle     = 172.5f;
    d.shutterPhase     = -90.0f;
    d.blurSamples      = 23;
    d.blurAdaptive     = false;

    d.base.scaleX    = 0.6f;
    d.base.scaleY    = 1.4f;
    d.base.linkScale = false;
    d.base.posX      = -0.3f;
    d.base.posY      = 0.15f;
    d.base.rot       = 8.25f;
    d.base.tiltX     = -18.0f;
    d.base.swivelY   = 42.5f;
    d.base.opacity   = 0.75f;
    d.base.defocus   = 2.25f;
    d.base.anchorX   = 0.2f;
    d.base.anchorY   = 0.9f;

    const int anchors[4] = { kAnchorClipStart, kAnchorClipEnd, kAnchorStretch, kAnchorTimeline };
    for (int i = 0; i < kMaxStages; ++i)
    {
        PresetStage& s = d.stages[i];
        s.enabled      = (i != 2);
        s.anchor       = anchors[i];
        s.startFrame   = -20.0f + i * 7.0f;
        s.endFrame     = 30.0f + i * 11.0f;
        s.scaleFrom    = 1.0f + i * 0.1f;
        s.scaleTo      = 1.5f + i * 0.1f;
        s.posXFrom     = -0.25f + i * 0.05f;
        s.posYFrom     = 0.1f;
        s.posXTo       = 0.4f;
        s.posYTo       = -0.2f - i * 0.01f;
        s.rotFrom      = -12.5f;
        s.rotTo        = 37.25f + i;
        s.linkScale    = (i % 2) == 0;
        s.scaleYFrom   = 0.8f + i * 0.05f;
        s.scaleYTo     = 2.25f - i * 0.1f;
        s.tiltXFrom    = -35.0f + i;
        s.tiltXTo      = 12.5f;
        s.swivelYFrom  = -90.0f;
        s.swivelYTo    = 15.75f + i;
        s.opacityFrom  = 0.0f;
        s.opacityTo    = 1.0f;
        s.defocusFrom  = 18.5f + i;
        s.defocusTo    = 0.0f;
        s.anchorX      = 0.25f;
        s.anchorY      = 0.75f;
        s.pathC1X      = 0.3f;  s.pathC1Y = -0.4f;
        s.pathC2X      = -0.15f; s.pathC2Y = 0.55f;
        s.offsetPos    = 3.0f + i;
        s.offsetScale  = -2.0f;
        s.offsetRot    = 7.5f;
        s.offsetTilt   = 1.0f;
        s.offsetSwivel = -4.25f;
        s.offsetOpacity = 6.0f + i;
        s.offsetDefocus = -3.5f + i;
        s.easingPreset = 7;      // Custom
        s.easeIn       = 33.0f;
        s.easeOut      = 66.0f;
        s.anticipation = -25.0f;
        s.overshoot    = 80.0f;
        s.bounceType   = (i % 3);
        s.bounceAmount = -45.0f + i * 10.0f;
        s.bounceCount  = 3.5f;
        s.bounceDamping = 40.0f;
        s.bounceStart  = 62.0f;
    }
    return d;
}

static void CheckStagesEqual(const PresetStage& a, const PresetStage& b, const std::string& what)
{
    Check(a.enabled == b.enabled, what + ": enabled");
    Check(a.anchor  == b.anchor,  what + ": anchor");
    CheckNear(a.startFrame,    b.startFrame,    1e-3, what + ": startFrame");
    CheckNear(a.endFrame,      b.endFrame,      1e-3, what + ": endFrame");
    CheckNear(a.scaleFrom,     b.scaleFrom,     1e-4, what + ": scaleFrom");
    CheckNear(a.scaleTo,       b.scaleTo,       1e-4, what + ": scaleTo");
    CheckNear(a.posXFrom,      b.posXFrom,      1e-4, what + ": posXFrom");
    CheckNear(a.posYFrom,      b.posYFrom,      1e-4, what + ": posYFrom");
    CheckNear(a.posXTo,        b.posXTo,        1e-4, what + ": posXTo");
    CheckNear(a.posYTo,        b.posYTo,        1e-4, what + ": posYTo");
    CheckNear(a.rotFrom,       b.rotFrom,       1e-3, what + ": rotFrom");
    CheckNear(a.rotTo,         b.rotTo,         1e-3, what + ": rotTo");
    Check(a.linkScale == b.linkScale, what + ": linkScale");
    CheckNear(a.scaleYFrom,    b.scaleYFrom,    1e-4, what + ": scaleYFrom");
    CheckNear(a.scaleYTo,      b.scaleYTo,      1e-4, what + ": scaleYTo");
    CheckNear(a.tiltXFrom,     b.tiltXFrom,     1e-3, what + ": tiltXFrom");
    CheckNear(a.tiltXTo,       b.tiltXTo,       1e-3, what + ": tiltXTo");
    CheckNear(a.swivelYFrom,   b.swivelYFrom,   1e-3, what + ": swivelYFrom");
    CheckNear(a.swivelYTo,     b.swivelYTo,     1e-3, what + ": swivelYTo");
    CheckNear(a.opacityFrom,   b.opacityFrom,   1e-4, what + ": opacityFrom");
    CheckNear(a.opacityTo,     b.opacityTo,     1e-4, what + ": opacityTo");
    CheckNear(a.defocusFrom,   b.defocusFrom,   1e-4, what + ": defocusFrom");
    CheckNear(a.defocusTo,     b.defocusTo,     1e-4, what + ": defocusTo");
    CheckNear(a.anchorX,       b.anchorX,       1e-4, what + ": anchorX");
    CheckNear(a.anchorY,       b.anchorY,       1e-4, what + ": anchorY");
    CheckNear(a.pathC1X,       b.pathC1X,       1e-4, what + ": pathC1X");
    CheckNear(a.pathC1Y,       b.pathC1Y,       1e-4, what + ": pathC1Y");
    CheckNear(a.pathC2X,       b.pathC2X,       1e-4, what + ": pathC2X");
    CheckNear(a.pathC2Y,       b.pathC2Y,       1e-4, what + ": pathC2Y");
    CheckNear(a.offsetPos,     b.offsetPos,     1e-3, what + ": offsetPos");
    CheckNear(a.offsetScale,   b.offsetScale,   1e-3, what + ": offsetScale");
    CheckNear(a.offsetRot,     b.offsetRot,     1e-3, what + ": offsetRot");
    CheckNear(a.offsetTilt,    b.offsetTilt,    1e-3, what + ": offsetTilt");
    CheckNear(a.offsetSwivel,  b.offsetSwivel,  1e-3, what + ": offsetSwivel");
    CheckNear(a.offsetOpacity, b.offsetOpacity, 1e-3, what + ": offsetOpacity");
    CheckNear(a.offsetDefocus, b.offsetDefocus, 1e-3, what + ": offsetDefocus");
    Check(a.easingPreset == b.easingPreset, what + ": easingPreset");
    CheckNear(a.easeIn,        b.easeIn,        1e-3, what + ": easeIn");
    CheckNear(a.easeOut,       b.easeOut,       1e-3, what + ": easeOut");
    CheckNear(a.anticipation,  b.anticipation,  1e-3, what + ": anticipation");
    CheckNear(a.overshoot,     b.overshoot,     1e-3, what + ": overshoot");
    Check(a.bounceType == b.bounceType, what + ": bounceType");
    CheckNear(a.bounceAmount,  b.bounceAmount,  1e-3, what + ": bounceAmount");
    CheckNear(a.bounceCount,   b.bounceCount,   1e-3, what + ": bounceCount");
    CheckNear(a.bounceDamping, b.bounceDamping, 1e-3, what + ": bounceDamping");
    CheckNear(a.bounceStart,   b.bounceStart,   1e-3, what + ": bounceStart");
}

static void TestRoundTrip()
{
    std::printf("Round trip\n");

    const PresetData in = BusyPreset();

    PresetData out;
    std::string err;
    Check(FromJson(ToJson(in), out, err), "a written preset parses back: " + err);

    Check(out.name == in.name, "name survives");
    Check(out.wholeEffect == in.wholeEffect, "scope survives");
    CheckNear(out.sourceClipLength, in.sourceClipLength, 1e-3, "source clip length survives");
    Check(out.stageCount == in.stageCount, "stage count survives");
    Check(out.filterMode == in.filterMode, "filter survives");
    Check(out.edgeMode   == in.edgeMode,   "edge survives");
    Check(out.blurEnabled  == in.blurEnabled,  "blur enabled survives");
    CheckNear(out.shutterAngle, in.shutterAngle, 1e-3, "shutter angle survives");
    CheckNear(out.shutterPhase, in.shutterPhase, 1e-3, "shutter phase survives");
    Check(out.blurSamples  == in.blurSamples,  "blur samples survives");
    Check(out.blurAdaptive == in.blurAdaptive, "blur adaptive survives");

    CheckNear(out.base.scaleX,  in.base.scaleX,  1e-4, "base scale X survives");
    CheckNear(out.base.defocus, in.base.defocus, 1e-4, "base blur survives");
    CheckNear(out.base.scaleY,  in.base.scaleY,  1e-4, "base scale Y survives");
    Check(out.base.linkScale == in.base.linkScale, "base link survives");
    CheckNear(out.base.posX,    in.base.posX,    1e-4, "base position X survives");
    CheckNear(out.base.posY,    in.base.posY,    1e-4, "base position Y survives");
    CheckNear(out.base.rot,     in.base.rot,     1e-3, "base rotation survives");
    CheckNear(out.base.tiltX,   in.base.tiltX,   1e-3, "base tilt survives");
    CheckNear(out.base.swivelY, in.base.swivelY, 1e-3, "base swivel survives");
    CheckNear(out.base.opacity, in.base.opacity, 1e-4, "base opacity survives");
    CheckNear(out.base.anchorX, in.base.anchorX, 1e-4, "base anchor X survives");
    CheckNear(out.base.anchorY, in.base.anchorY, 1e-4, "base anchor Y survives");

    for (int i = 0; i < kMaxStages; ++i)
        CheckStagesEqual(out.stages[i], in.stages[i], "stage " + std::to_string(i + 1));

    // Writing what was read must produce the identical file, or repeated
    // save/load cycles would drift.
    Check(ToJson(out) == ToJson(in), "re-serialising is byte-identical");
}

static void TestSingleStageScope()
{
    std::printf("Single-stage presets\n");

    PresetData in = BusyPreset();
    in.wholeEffect = false;

    const std::string json = ToJson(in);

    // A stage preset must not carry three unused stages around.
    size_t count = 0;
    for (size_t p = json.find("\"enabled\""); p != std::string::npos;
         p = json.find("\"enabled\"", p + 1)) ++count;
    Check(count == 1, "a stage preset writes exactly one stage");

    PresetData out;
    std::string err;
    Check(FromJson(json, out, err), "stage preset parses: " + err);
    Check(!out.wholeEffect, "scope reads back as a single stage");
    CheckStagesEqual(out.stages[0], in.stages[0], "the saved stage");
}

static void TestMalformedInputIsRejected()
{
    std::printf("Malformed input is rejected\n");

    const char* bad[] = {
        "",
        "   ",
        "not json at all",
        "{",
        "{ \"stages\": [",
        "{ \"stages\": [ { \"enabled\": true ",
        "{ \"name\": \"unterminated }",
        "[]",
        "{ \"name\": \"no stages here\" }",
    };

    for (const char* b : bad)
    {
        PresetData out = PresetData::Default();
        out.name = "SENTINEL";
        std::string err;

        const bool ok = FromJson(b, out, err);
        Check(!ok, std::string("rejects: ") + (b[0] ? b : "(empty)"));
        Check(!err.empty(), "a rejection explains itself");

        // The caller's data must be untouched, never half-populated.
        Check(out.name == "SENTINEL", "a failed parse leaves the target alone");
    }
}

static void TestMissingKeysUseDefaults()
{
    std::printf("Missing keys fall back to defaults\n");

    // Deterministic loading: the same file must produce the same result no
    // matter what the target held first, so absent keys resolve to defaults
    // rather than to whatever was already there.
    const std::string minimal =
        "{ \"stages\": [ { \"scaleTo\": 2.5 } ] }";

    PresetData out = BusyPreset();          // deliberately full of other values
    std::string err;
    Check(FromJson(minimal, out, err), "a minimal preset parses: " + err);

    const PresetStage def = PresetStage::Default();
    CheckNear(out.stages[0].scaleTo, 2.5, 1e-4, "the stated key is applied");
    CheckNear(out.stages[0].scaleFrom, def.scaleFrom, 1e-4, "an absent key uses the default");

    // Every preset written before the blur existed lacks its keys; those must
    // load sharp, not inherit whatever blur the target held.
    CheckNear(out.stages[0].defocusFrom, 0.0, 1e-6, "an old preset loads without blur (A)");
    CheckNear(out.stages[0].defocusTo,   0.0, 1e-6, "an old preset loads without blur (B)");
    CheckNear(out.base.defocus,          0.0, 1e-6, "an old preset loads without base blur");
    CheckNear(out.stages[0].easeIn,    def.easeIn,    1e-4, "absent easing uses the default");
    Check(out.stages[0].anchor == def.anchor, "an absent anchor uses the default");

    // Stages beyond those present likewise reset, rather than retaining the
    // previous setup's values.
    CheckNear(out.stages[3].scaleTo, def.scaleTo, 1e-4, "unlisted stages reset to defaults");
}

static void TestUnknownKeysIgnored()
{
    std::printf("Unknown keys are ignored\n");

    // A file written by a newer build must still load.
    const std::string future =
        "{ \"schemaVersion\": 99, \"somethingNew\": 1.5, "
        "\"nested\": { \"a\": [1,2,3] }, \"listy\": [{\"x\":1}], "
        "\"stages\": [ { \"scaleTo\": 3, \"futureField\": \"hello\" } ] }";

    PresetData out;
    std::string err;
    Check(FromJson(future, out, err), "a newer-schema preset still parses: " + err);
    CheckNear(out.stages[0].scaleTo, 3.0, 1e-4, "known keys still read correctly");
    Check(out.schemaVersion == 99, "the schema version is preserved");
}

static void TestPreBaseTransformPresetsStillLoad()
{
    std::printf("Presets written before the base transform still load\n");

    // A real file as written before split scale, orthographic rotation and the
    // base pose existed: no "base" object, and no scaleY/tilt/swivel keys. It
    // must load unchanged in meaning, which means every new channel lands
    // neutral rather than on whatever the target happened to hold.
    const std::string legacy =
        "{\n"
        "  \"schemaVersion\": 1,\n"
        "  \"name\": \"Punch In\",\n"
        "  \"scope\": \"effect\",\n"
        "  \"sourceClipLength\": 155,\n"
        "  \"stageCount\": 1,\n"
        "  \"stages\": [ { \"enabled\": true, \"scaleFrom\": 1, \"scaleTo\": 1.4,\n"
        "                  \"startFrame\": 0, \"endFrame\": 18 } ]\n"
        "}";

    PresetData out = BusyPreset();          // deliberately non-neutral to begin with
    std::string err;
    Check(FromJson(legacy, out, err), "a pre-change preset parses: " + err);

    CheckNear(out.stages[0].scaleTo, 1.4, 1e-4, "the old keys still mean what they did");

    // Split scale absent means the axes stay linked, so Scale Y is not consulted
    // at all and the move is uniform exactly as it was.
    Check(out.stages[0].linkScale, "an absent linkScale leaves the axes linked");
    CheckNear(out.stages[0].tiltXFrom,   0.0, 1e-4, "absent tilt is neutral");
    CheckNear(out.stages[0].tiltXTo,     0.0, 1e-4, "absent tilt is neutral at the end too");
    CheckNear(out.stages[0].swivelYFrom, 0.0, 1e-4, "absent swivel is neutral");
    CheckNear(out.stages[0].swivelYTo,   0.0, 1e-4, "absent swivel is neutral at the end too");

    Check(out.base.IsNeutral(), "an absent base object leaves the resting pose neutral");
    CheckNear(out.base.anchorX, 0.5, 1e-4, "an absent base anchor centres");
    CheckNear(out.base.anchorY, 0.5, 1e-4, "an absent base anchor centres vertically");
}

static void TestRescaleTiming()
{
    std::printf("Fit-to-clip rescaling\n");

    PresetData d = PresetData::Default();
    d.sourceClipLength = 155.0f;
    d.stageCount = 4;

    d.stages[0].anchor = kAnchorClipStart; d.stages[0].startFrame =   0.0f; d.stages[0].endFrame = 20.0f;
    d.stages[1].anchor = kAnchorClipEnd;   d.stages[1].startFrame = -18.0f; d.stages[1].endFrame =  0.0f;
    d.stages[2].anchor = kAnchorStretch;   d.stages[2].startFrame =   0.0f; d.stages[2].endFrame = 100.0f;
    d.stages[3].anchor = kAnchorTimeline;  d.stages[3].startFrame =  10.0f; d.stages[3].endFrame = 30.0f;

    // Channel offsets share the stage's units, so they must scale with it on a
    // frame anchor and stay untouched on Stretch, where they are percentages.
    d.stages[0].offsetOpacity = 6.0f;
    d.stages[0].offsetScale   = 0.0f;
    d.stages[2].offsetOpacity = 10.0f;

    RescaleTiming(d, 310.0f);               // exactly double

    CheckNear(d.stages[0].startFrame,  0.0, 1e-3, "clip-start scales: start");
    CheckNear(d.stages[0].endFrame,   40.0, 1e-3, "clip-start scales: end");
    CheckNear(d.stages[1].startFrame,-36.0, 1e-3, "clip-end scales: start");
    CheckNear(d.stages[1].endFrame,    0.0, 1e-3, "clip-end scales: end");

    // The whole point: Stretch is already proportional, so scaling it here
    // would apply the ratio twice and break the one anchor built for this.
    CheckNear(d.stages[2].startFrame,   0.0, 1e-3, "stretch is untouched: start");
    CheckNear(d.stages[2].endFrame,   100.0, 1e-3, "stretch is untouched: end");

    CheckNear(d.stages[3].endFrame,   60.0, 1e-3, "frame-based timeline stage scales");
    CheckNear(d.sourceClipLength,    310.0, 1e-3, "the recorded length is updated");

    CheckNear(d.stages[0].offsetOpacity, 12.0, 1e-3, "channel offsets scale with the stage");
    CheckNear(d.stages[0].offsetScale,    0.0, 1e-6, "a zero offset stays exactly zero");
    CheckNear(d.stages[2].offsetOpacity, 10.0, 1e-3, "stretch offsets are untouched");
}

static void TestRescaleEdgeCases()
{
    std::printf("Rescale edge cases\n");

    // A short punch must not collapse to a zero-length instant cut when moved
    // to a much shorter clip.
    PresetData tiny = PresetData::Default();
    tiny.sourceClipLength = 300.0f;
    tiny.stages[0].anchor = kAnchorClipStart;
    tiny.stages[0].startFrame = 0.0f;
    tiny.stages[0].endFrame   = 4.0f;
    RescaleTiming(tiny, 10.0f);             // ratio 0.033, so 4 -> 0.13
    Check(std::fabs(tiny.stages[0].endFrame - tiny.stages[0].startFrame) >= 1.0f,
          "a collapsed span is clamped to at least one frame");

    // A backwards span keeps its direction when clamped.
    PresetData rev = PresetData::Default();
    rev.sourceClipLength = 300.0f;
    rev.stages[0].anchor = kAnchorClipEnd;
    rev.stages[0].startFrame = 4.0f;
    rev.stages[0].endFrame   = 0.0f;
    RescaleTiming(rev, 10.0f);
    Check(rev.stages[0].endFrame < rev.stages[0].startFrame, "a reversed span stays reversed");

    // Unknown lengths must leave everything exactly alone rather than scaling
    // by a guess or dividing by zero.
    for (float src : { 0.0f, -5.0f })
    {
        PresetData d = PresetData::Default();
        d.sourceClipLength = src;
        d.stages[0].startFrame = 3.0f;
        d.stages[0].endFrame   = 9.0f;
        RescaleTiming(d, 100.0f);
        CheckNear(d.stages[0].endFrame, 9.0, 1e-4, "unknown source length is a no-op");
    }

    PresetData d = PresetData::Default();
    d.sourceClipLength = 100.0f;
    d.stages[0].startFrame = 3.0f;
    d.stages[0].endFrame   = 9.0f;
    RescaleTiming(d, 0.0f);
    CheckNear(d.stages[0].endFrame, 9.0, 1e-4, "unknown target length is a no-op");
}

static void TestNameEscaping()
{
    std::printf("Preset names with awkward characters\n");

    PresetData in = PresetData::Default();
    in.name = "Zoom \"Hard\" \\ Fast\ttab";

    PresetData out;
    std::string err;
    Check(FromJson(ToJson(in), out, err), "a quoted name parses: " + err);
    Check(out.name == in.name, "quotes, backslashes and tabs survive");
}

////////////////////////////////////////////////////////////////////////////////

static void TestOpacityUnits()
{
    std::printf("Preset opacity is in parameter units, not renderer units\n");

    // Two unit systems meet here and only opacity differs between them: Stage
    // (the renderer's struct) carries 0..1, while a PresetStage holds raw
    // parameter values and the Opacity parameter is a percentage. Getting this
    // backwards makes a stage one percent opaque instead of fully opaque, which
    // reads as "the image vanished" rather than as an obviously wrong number.
    const PresetStage def = PresetStage::Default();
    CheckNear(def.opacityFrom, 100.0, 1e-3, "a default stage is fully opaque, not 1%");
    CheckNear(def.opacityTo,   100.0, 1e-3, "both ends default to fully opaque");

    // The path that actually bit: a preset written without opacity keys. Before
    // the fix this loaded as 1 and the clip came back all but invisible.
    PresetData out = BusyPreset();
    std::string err;
    Check(FromJson("{ \"stages\": [ { \"scaleTo\": 2 } ] }", out, err),
          "a preset with no opacity keys parses: " + err);
    CheckNear(out.stages[0].opacityFrom, 100.0, 1e-3,
              "an absent opacity key loads as fully opaque");
    CheckNear(out.stages[0].opacityTo,   100.0, 1e-3,
              "an absent opacity key loads as fully opaque at the other end too");

    // And a stage cleared by Flatten, which uses the same defaults.
    CheckNear(PresetStage::Default().opacityTo, 100.0, 1e-3,
              "a cleared stage is fully opaque");

    // Round-tripping a real percentage must not rescale it.
    PresetData in = PresetData::Default();
    in.stages[0].opacityFrom = 35.0f;
    in.stages[0].opacityTo   = 90.0f;
    PresetData back;
    Check(FromJson(ToJson(in), back, err), "opacity round-trips: " + err);
    CheckNear(back.stages[0].opacityFrom, 35.0, 1e-3, "opacity survives unscaled");
    CheckNear(back.stages[0].opacityTo,   90.0, 1e-3, "opacity survives unscaled at the end");
}

static void TestSettings()
{
    std::printf("Preferences round-trip and survive a bad file\n");

    Settings s;
    s.presetFolder = "D:\\Projects\\My Presets";

    Settings out;
    std::string err;
    Check(SettingsFromJson(SettingsToJson(s), out, err), "preferences parse back: " + err);
    Check(out.presetFolder == s.presetFolder, "the folder survives a round trip");

    // Backslashes are the whole point here: a Windows path is nothing but
    // escape characters as far as JSON is concerned, and getting this wrong
    // would corrupt the path a little further on every save.
    Check(SettingsToJson(s).find("\\\\") != std::string::npos,
          "backslashes are escaped on the way out");
    Check(SettingsToJson(out) == SettingsToJson(s), "re-serialising is byte-identical");

    // An empty folder means "use the default" and must not become a stored path.
    Settings empty;
    Check(SettingsFromJson(SettingsToJson(Settings::Default()), empty, err),
          "default preferences parse: " + err);
    Check(empty.presetFolder.empty(), "an unset folder stays unset");

    // A corrupt or truncated file falls back to defaults rather than taking the
    // plugin down. The caller's copy must be left alone, exactly as for presets.
    const char* bad[] = { "", "   ", "not json", "{", "{ \"presetFolder\": ", "[]" };
    for (const char* b : bad)
    {
        Settings target;
        target.presetFolder = "SENTINEL";
        std::string e;
        Check(!SettingsFromJson(b, target, e), std::string("rejects: ") + (b[0] ? b : "(empty)"));
        Check(target.presetFolder == "SENTINEL", "a failed parse leaves the target alone");
    }

    // A file from a newer build with keys this one does not know must still load.
    Settings future;
    Check(SettingsFromJson("{ \"presetFolder\": \"C:\\\\X\", \"somethingNew\": 3 }", future, err),
          "unknown preference keys are ignored: " + err);
    Check(future.presetFolder == "C:\\X", "known keys still read correctly");
}

static void TestCurvePresets()
{
    std::printf("Curve presets round-trip and stay distinct from effect presets\n");

    CurvePreset c = CurvePreset::Default();
    c.name          = "Heavy Settle";
    c.easeIn        = 12.5f;
    c.easeOut       = 71.0f;
    c.anticipation  = -30.0f;
    c.overshoot     = 95.0f;
    c.bounceType    = kBounceSpring;
    c.bounceAmount  = -42.0f;
    c.bounceCount   = 5.0f;
    c.bounceDamping = 33.0f;
    c.bounceStart   = 62.0f;

    CurvePreset out;
    std::string err;
    Check(CurveFromJson(CurveToJson(c), out, err), "a curve parses back: " + err);

    Check(out.name == c.name, "name survives");
    CheckNear(out.easeIn,        c.easeIn,        1e-3, "easeIn survives");
    CheckNear(out.easeOut,       c.easeOut,       1e-3, "easeOut survives");
    CheckNear(out.anticipation,  c.anticipation,  1e-3, "anticipation survives");
    CheckNear(out.overshoot,     c.overshoot,     1e-3, "overshoot survives");
    Check(out.bounceType == c.bounceType, "bounce type survives");
    CheckNear(out.bounceAmount,  c.bounceAmount,  1e-3, "bounce amount survives");
    CheckNear(out.bounceCount,   c.bounceCount,   1e-3, "bounce count survives");
    CheckNear(out.bounceDamping, c.bounceDamping, 1e-3, "bounce damping survives");
    CheckNear(out.bounceStart,   c.bounceStart,   1e-3, "bounce start survives");
    Check(CurveToJson(out) == CurveToJson(c), "re-serialising is byte-identical");

    // The thumbnail is drawn from ToEasing(), so it has to be the same curve the
    // renderer would animate -- otherwise the library would show one shape and
    // apply another, which is the single worst failure this feature could have.
    const Easing fromCurve = out.ToEasing();
    const Easing direct    = MakeEasing(c.easeIn, c.easeOut, c.anticipation, c.overshoot,
                                        c.bounceType, c.bounceAmount, c.bounceCount,
                                        c.bounceDamping, c.bounceStart);
    for (int k = 0; k <= 10; ++k)
    {
        const float p = static_cast<float>(k) / 10.0f;
        CheckNear(ApplyEasing(p, fromCurve), ApplyEasing(p, direct), 1e-5,
                  "the previewed curve is the curve that gets applied");
    }

    // An effect preset must not read as a curve. Both are .json in folders the
    // user can rearrange, so the type tag is the only thing keeping a whole
    // saved setup from being silently accepted as nine defaulted numbers.
    PresetData effect = PresetData::Default();
    CurvePreset target = CurvePreset::Default();
    target.name = "SENTINEL";
    Check(!CurveFromJson(ToJson(effect), target, err),
          "an effect preset is refused as a curve");
    Check(target.name == "SENTINEL", "a refused load leaves the target alone");

    // And the converse: a curve file is not a valid effect preset either.
    PresetData pTarget = PresetData::Default();
    pTarget.name = "SENTINEL";
    Check(!FromJson(CurveToJson(c), pTarget, err),
          "a curve is refused as an effect preset");
    Check(pTarget.name == "SENTINEL", "a refused load leaves the preset alone");

    // Missing keys inside a genuine curve resolve to defaults, and unknown keys
    // from a newer build are ignored.
    CurvePreset partial;
    Check(CurveFromJson("{ \"type\": \"curve\", \"easeOut\": 90, \"whatIsThis\": 1 }",
                        partial, err), "a sparse curve parses: " + err);
    CheckNear(partial.easeOut, 90.0, 1e-3, "the stated key is applied");
    CheckNear(partial.easeIn, CurvePreset::Default().easeIn, 1e-3,
              "an absent key uses the default");

    const char* bad[] = { "", "   ", "not json", "{", "{ \"type\": \"effect\" }", "[]" };
    for (const char* b : bad)
    {
        CurvePreset t;
        t.name = "SENTINEL";
        std::string e;
        Check(!CurveFromJson(b, t, e), std::string("rejects: ") + (b[0] ? b : "(empty)"));
        Check(t.name == "SENTINEL", "a failed parse leaves the target alone");
    }
}

static void TestFileNameSanitising()
{
    std::printf("Curve names are reduced to something writable\n");

    // The name becomes the file name, so anything Windows forbids has to go or
    // the save fails with an error about a path rather than about the name.
    Check(SanitiseFileName("Heavy Settle") == "Heavy Settle", "an ordinary name is untouched");
    Check(SanitiseFileName("a/b\\c:d*e?f\"g<h>i|j") == "abcdefghij", "illegal characters go");
    Check(SanitiseFileName("  padded  ") == "padded", "surrounding spaces go");
    Check(SanitiseFileName("...") == "", "a name of only dots is left empty, not unwritable");
    Check(SanitiseFileName("") == "", "an empty name stays empty");
    Check(SanitiseFileName("   ") == "", "whitespace only is empty");
    Check(SanitiseFileName("trailing.") == "trailing", "a trailing dot goes");
}

// --- Out animations made from a copied stage ---------------------------------

/// A PresetStage as the engine sees it: opacity 0..1, easing as a curve.
static Stage ToEngine(const PresetStage& p)
{
    Stage s = Stage::Default();
    s.enabled = p.enabled;           s.anchor = p.anchor;
    s.startFrame = p.startFrame;     s.endFrame = p.endFrame;
    s.scaleFrom = p.scaleFrom;       s.scaleTo = p.scaleTo;
    s.scaleYFrom = p.scaleYFrom;     s.scaleYTo = p.scaleYTo;   s.linkScale = p.linkScale;
    s.posXFrom = p.posXFrom;         s.posXTo = p.posXTo;
    s.posYFrom = p.posYFrom;         s.posYTo = p.posYTo;
    s.rotFrom = p.rotFrom;           s.rotTo = p.rotTo;
    s.tiltXFrom = p.tiltXFrom;       s.tiltXTo = p.tiltXTo;
    s.swivelYFrom = p.swivelYFrom;   s.swivelYTo = p.swivelYTo;
    s.opacityFrom = p.opacityFrom * 0.01f;  s.opacityTo = p.opacityTo * 0.01f;
    s.defocusFrom = p.defocusFrom;   s.defocusTo = p.defocusTo;
    s.anchorX = p.anchorX;           s.anchorY = p.anchorY;
    s.pathC1X = p.pathC1X;  s.pathC1Y = p.pathC1Y;  s.pathC2X = p.pathC2X;  s.pathC2Y = p.pathC2Y;
    s.offsetPos = p.offsetPos;       s.offsetScale = p.offsetScale;  s.offsetRot = p.offsetRot;
    s.offsetTilt = p.offsetTilt;     s.offsetSwivel = p.offsetSwivel;
    s.offsetOpacity = p.offsetOpacity;  s.offsetDefocus = p.offsetDefocus;
    s.easing = MakeEasing(p.easeIn, p.easeOut, p.anticipation, p.overshoot, p.bounceType,
                          p.bounceAmount, p.bounceCount, p.bounceDamping, p.bounceStart);
    return s;
}

/// A slide-in from the left that lands on the resting pose, with a bent path,
/// a zoom, a turn, a fade, a blur, and two channels trailing the move.
static PresetStage SlideIn()
{
    PresetStage s = PresetStage::Default();
    s.enabled = true;
    s.anchor = kAnchorClipStart;  s.startFrame = 0.0f;  s.endFrame = 24.0f;
    s.posXFrom = -1.0f;  s.posYFrom = 0.1f;  s.posXTo = 0.0f;  s.posYTo = 0.0f;
    s.scaleFrom = 0.6f;  s.scaleTo = 1.0f;   s.scaleYFrom = 0.6f;  s.scaleYTo = 1.0f;
    s.rotFrom = -45.0f;  s.rotTo = 0.0f;
    s.opacityFrom = 0.0f;  s.opacityTo = 100.0f;
    s.defocusFrom = 30.0f; s.defocusTo = 0.0f;
    s.pathC1X = 0.0f;  s.pathC1Y = 0.25f;  s.pathC2X = 0.1f;  s.pathC2Y = -0.05f;
    s.offsetPos = 3.0f;  s.offsetOpacity = 6.0f;
    s.easingPreset = kEasingCustom;
    s.easeIn = 10.0f;  s.easeOut = 70.0f;  s.anticipation = 20.0f;  s.overshoot = 35.0f;
    s.bounceType = kBounceNone;
    return s;
}

static AnimParams Animation(const PresetStage* stages, int count, float clipLength)
{
    AnimParams a = AnimParams::Default();
    a.stageCount = count;
    a.clipStart  = 1000.0f;
    a.clipLength = clipLength;
    for (int i = 0; i < count; ++i) a.stages[i] = ToEngine(stages[i]);
    return a;
}

static void CheckSamePose(const AnimParams& a, float ta, const AnimParams& b, float tb,
                          const std::string& what)
{
    const float W = 1920.0f, H = 1080.0f;
    const Mat3 ma = EvaluateTransform(a, ta, W, H), mb = EvaluateTransform(b, tb, W, H);
    double worst = 0.0;
    for (int i = 0; i < 6; ++i)
    {
        // Translation terms are in pixels; compare them on the same footing as
        // the unit-less ones by scaling down to image widths.
        const double scale = (i == 2 || i == 5) ? 1.0 / W : 1.0;
        worst = std::fmax(worst, std::fabs((ma.m[i] - mb.m[i]) * scale));
    }
    Check(worst < 2e-3, what + ": transform (worst " + std::to_string(worst) + ")");
    CheckNear(EvaluateOpacity(a, ta), EvaluateOpacity(b, tb), 2e-3, what + ": opacity");
    CheckNear(EvaluateDefocus(a, ta), EvaluateDefocus(b, tb), 2e-2, what + ": blur");
}

static void TestOutStageReverse()
{
    std::printf("Paste Reversed plays the intro backwards at the end of the clip\n");

    const PresetStage in  = SlideIn();
    const PresetStage out = MakeOutStage(in, kOutReverse);

    Check(out.enabled, "the out stage is enabled");
    Check(out.anchor == kAnchorClipEnd, "a Clip Start intro becomes a Clip End outro");
    CheckNear(out.startFrame, -24.0, 1e-6, "out starts 24 frames before the last frame");
    CheckNear(out.endFrame,     0.0, 1e-6, "and ends on it");
    CheckNear(out.offsetPos, -3.0, 1e-6, "a channel that trailed now leads");
    CheckNear(out.offsetOpacity, -6.0, 1e-6, "the fade's offset mirrors too");

    // The whole point: intro + outro played at mirrored times. Frame k of the
    // intro and frame (last - k) of the composed animation must be the same
    // picture -- position along the bent path, zoom, turn, fade and blur.
    const float L = 200.0f, last = L - 1.0f;
    const PresetStage both[2] = { in, out };
    const AnimParams anim  = Animation(both, 2, L);
    const AnimParams intro = Animation(&in, 1, L);
    for (int k = -8; k <= 40; k += 4)
        CheckSamePose(anim, last - static_cast<float>(k), intro, static_cast<float>(k),
                      "frame " + std::to_string(k) + " mirrored");

    // Between the two, the picture rests exactly where the intro left it.
    CheckSamePose(anim, 100.0f, intro, 100.0f, "mid-clip rests on the intro's end pose");
}

static void TestOutStageContinue()
{
    std::printf("Paste Continued carries the move on, leaving the way it arrived\n");

    const PresetStage in  = SlideIn();
    const PresetStage out = MakeOutStage(in, kOutContinue);

    // Movement continues by the same amount again; fade and blur reverse.
    CheckNear(out.posXFrom, 0.0, 1e-6, "starts from neutral");
    CheckNear(out.posXTo,   1.0, 1e-6, "moves on by another full width");
    CheckNear(out.posYTo,  -0.1, 1e-6, "and the same vertical drift");
    CheckNear(out.rotTo,   45.0, 1e-6, "turns on by the same angle");
    CheckNear(out.scaleTo, 1.0 / 0.6, 1e-5, "zooms on by the same ratio");
    CheckNear(out.opacityTo, 0.0, 1e-6, "the fade-in becomes a fade-out");
    CheckNear(out.defocusTo, 30.0, 1e-6, "the blur-in becomes a blur-out");

    // The path is the intro's reflected through the landing point, so it
    // leaves along the line it arrived on: no kink where the stages meet.
    const Stage si = ToEngine(in), so = ToEngine(out);
    float a1x, a1y, a2x, a2y, b1x, b1y, b2x, b2y;
    PathControlPoints(si, a1x, a1y, a2x, a2y);
    PathControlPoints(so, b1x, b1y, b2x, b2y);
    const float inX = si.posXTo - a2x, inY = si.posYTo - a2y;   // arrival tangent
    const float outX = b1x - so.posXFrom, outY = b1y - so.posYFrom;   // departure tangent
    CheckNear(inX * outY - inY * outX, 0.0, 1e-6, "departure is parallel to arrival");
    Check(inX * outX + inY * outY > 0.0f, "and in the same direction, not doubling back");
    for (float e = 0.0f; e <= 1.0f; e += 0.25f)
    {
        float ix, iy, ox, oy;
        EvaluatePath(si, 1.0f - e, ix, iy);
        EvaluatePath(so, e, ox, oy);
        CheckNear(ox, (si.posXTo - ix), 1e-5, "path point reflects through the landing (x)");
        CheckNear(oy, (si.posYTo - iy), 1e-5, "path point reflects through the landing (y)");
    }

    // On the last frame the picture is the intro's start, carried through the
    // landing point to the other side.
    const float L = 200.0f;
    const PresetStage both[2] = { in, out };
    const AnimParams anim = Animation(both, 2, L);
    PresetStage expect = PresetStage::Default();
    expect.enabled = true;
    expect.posXFrom = expect.posXTo = 1.0f;   expect.posYFrom = expect.posYTo = -0.1f;
    expect.rotFrom = expect.rotTo = 45.0f;
    expect.scaleFrom = expect.scaleTo = 1.0f / 0.6f;
    expect.scaleYFrom = expect.scaleYTo = 1.0f / 0.6f;
    expect.opacityFrom = expect.opacityTo = 0.0f;
    expect.defocusFrom = expect.defocusTo = 30.0f;
    CheckSamePose(anim, L - 1.0f, Animation(&expect, 1, L), 0.0f, "last frame is the continued pose");

    // Growing from nothing has no ratio to continue: it shrinks back instead.
    PresetStage grow = SlideIn();
    grow.scaleFrom = 0.0f;  grow.scaleYFrom = 0.0f;
    CheckNear(MakeOutStage(grow, kOutContinue).scaleTo, 0.0, 1e-6,
              "a grow-from-zero continues as a shrink to zero");
    PresetStage zoom = SlideIn();
    zoom.scaleFrom = 0.8f;
    CheckNear(MakeOutStage(zoom, kOutContinue).scaleTo, 1.25, 1e-5, "0.8 -> 1 continues to 1.25");
}

static void TestOutStageCurve()
{
    std::printf("The out stage's curve is the intro's played backwards\n");

    // f_out(t) == 1 - f_in(1 - t), for presets and hand-made curves alike.
    struct Case { const char* name; float in, out, antic, over; };
    const Case cases[] = {
        { "smooth",    42.0f, 42.0f,  0.0f,  0.0f },
        { "ease in",   42.0f,  0.0f,  0.0f,  0.0f },
        { "overshoot",  0.0f, 32.0f,  0.0f, 80.0f },
        { "custom",    70.0f, 10.0f, 30.0f, 60.0f },
    };
    for (const Case& c : cases)
    {
        PresetStage s = SlideIn();
        s.easeIn = c.in;  s.easeOut = c.out;  s.anticipation = c.antic;  s.overshoot = c.over;
        const Easing fin  = ToEngine(s).easing;
        const Easing fout = ToEngine(MakeOutStage(s, kOutReverse)).easing;
        double worst = 0.0;
        for (int i = 0; i <= 40; ++i)
        {
            const float t = i / 40.0f;
            worst = std::fmax(worst, std::fabs(ApplyEasing(t, fout) - (1.0f - ApplyEasing(1.0f - t, fin))));
        }
        Check(worst < 1e-3, std::string(c.name) + " reverses exactly (worst " + std::to_string(worst) + ")");
    }

    // The preset name follows when a preset matches, otherwise Custom.
    const auto renamed = [](int preset) {
        PresetStage s = SlideIn();
        const EasingPresetValues v = PresetValues(preset);
        s.easingPreset = preset;
        s.easeIn = v.easeIn;  s.easeOut = v.easeOut;
        s.anticipation = v.anticipation;  s.overshoot = v.overshoot;
        s.bounceType = v.bounceType;  s.bounceAmount = v.bounceAmount;
        s.bounceCount = v.bounceCount;  s.bounceDamping = v.bounceDamping;
        s.bounceStart = v.bounceStart;
        return MakeOutStage(s, kOutReverse);
    };
    Check(renamed(kEasingEaseIn).easingPreset  == kEasingEaseOut, "Ease In becomes Ease Out");
    Check(renamed(kEasingEaseOut).easingPreset == kEasingEaseIn,  "Ease Out becomes Ease In");
    Check(renamed(kEasingSmooth).easingPreset  == kEasingSmooth,  "Smooth stays Smooth");
    Check(renamed(kEasingLinear).easingPreset  == kEasingLinear,  "Linear stays Linear");
    Check(renamed(kEasingOvershoot).easingPreset == kEasingCustom, "Overshoot reversed is Custom");

    // A bounce cannot ring before a move starts; it becomes a pull-back.
    const PresetStage b = renamed(kEasingBounce);
    Check(b.bounceType == kBounceNone, "a reversed bounce stops bouncing");
    CheckNear(b.anticipation, PresetValues(kEasingBounce).bounceAmount, 1e-6,
              "and anticipates by the bounce's strength");
    Check(b.easingPreset == kEasingCustom, "and is Custom");
}

static void TestOutStageTiming()
{
    std::printf("Out stage timing mirrors across the clip, whatever the anchor\n");

    PresetStage s = SlideIn();
    s.anchor = kAnchorStretch;  s.startFrame = 10.0f;  s.endFrame = 30.0f;
    PresetStage o = MakeOutStage(s, kOutReverse);
    Check(o.anchor == kAnchorStretch, "Stretch stays Stretch");
    CheckNear(o.startFrame, 70.0, 1e-5, "10..30 % mirrors to 70..");
    CheckNear(o.endFrame,   90.0, 1e-5, "..90 %");

    s.anchor = kAnchorClipEnd;  s.startFrame = -30.0f;  s.endFrame = -5.0f;
    o = MakeOutStage(s, kOutContinue);
    Check(o.anchor == kAnchorClipStart, "an outro pasted this way becomes an intro");
    CheckNear(o.startFrame,  5.0, 1e-6, "-30..-5 from the end mirrors to 5..");
    CheckNear(o.endFrame,   30.0, 1e-6, "..30 from the start");

    s.anchor = kAnchorTimeline;  s.startFrame = 1000.0f;  s.endFrame = 1024.0f;
    o = MakeOutStage(s, kOutReverse);
    Check(o.anchor == kAnchorClipEnd, "a Timeline stage keeps its length but ends on the last frame");
    CheckNear(o.startFrame, -24.0, 1e-6, "24 frames long");
    CheckNear(o.endFrame,     0.0, 1e-6, "ending on the last frame");

    Check(SameStage(SlideIn(), SlideIn()), "a stage is the same as its copy");
    PresetStage moved = SlideIn();
    moved.posXFrom += 0.01f;
    Check(!SameStage(SlideIn(), moved), "and not once a value differs");
}

int main()
{
    std::printf("=== MultiTransform preset tests ===\n");

    TestRoundTrip();
    TestSingleStageScope();
    TestMalformedInputIsRejected();
    TestMissingKeysUseDefaults();
    TestUnknownKeysIgnored();
    TestPreBaseTransformPresetsStillLoad();
    TestRescaleTiming();
    TestRescaleEdgeCases();
    TestNameEscaping();
    TestOpacityUnits();
    TestSettings();
    TestCurvePresets();
    TestFileNameSanitising();
    TestOutStageReverse();
    TestOutStageContinue();
    TestOutStageCurve();
    TestOutStageTiming();

    std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
    if (g_failures == 0) std::printf("ALL TESTS PASSED\n");
    return g_failures == 0 ? 0 : 1;
}
