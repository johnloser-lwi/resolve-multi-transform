#include "Preset.h"

#include "Json.h"
#include "ParamNames.h"   // easing preset table, for naming a reversed curve

#include <cmath>

namespace mtx {

////////////////////////////////////////////////////////////////////////////////
// Defaults

PresetStage PresetStage::Default()
{
    // Mirrors Stage::Default() so a preset missing a key lands on the same value
    // a fresh stage would have.
    const Stage s = Stage::Default();

    PresetStage p;
    p.enabled      = s.enabled;
    p.anchor       = s.anchor;
    p.startFrame   = s.startFrame;
    p.endFrame     = s.endFrame;
    p.scaleFrom    = s.scaleFrom;    p.scaleTo    = s.scaleTo;
    p.scaleYFrom   = s.scaleYFrom;   p.scaleYTo   = s.scaleYTo;
    p.linkScale    = s.linkScale;
    p.posXFrom     = s.posXFrom;     p.posYFrom   = s.posYFrom;
    p.posXTo       = s.posXTo;       p.posYTo     = s.posYTo;
    p.rotFrom      = s.rotFrom;      p.rotTo      = s.rotTo;
    p.tiltXFrom    = s.tiltXFrom;    p.tiltXTo    = s.tiltXTo;
    p.swivelYFrom  = s.swivelYFrom;  p.swivelYTo  = s.swivelYTo;
    // Opacity, and only opacity, is stored in different units in the two
    // structs: Stage carries 0..1 because that is what the renderer multiplies
    // by, while a preset stores raw *parameter* values -- and the Opacity
    // parameter is a percentage. Copying s.opacityFrom straight across gave a
    // default of 1, meaning one percent, so any preset written without opacity
    // keys loaded as very nearly invisible. Every other field means the same
    // thing in both, which is exactly why this one slipped through.
    p.opacityFrom  = 100.0f;         p.opacityTo  = 100.0f;
    p.defocusFrom  = s.defocusFrom;  p.defocusTo  = s.defocusTo;
    p.anchorX      = s.anchorX;      p.anchorY    = s.anchorY;
    p.pathC1X      = s.pathC1X;      p.pathC1Y    = s.pathC1Y;
    p.pathC2X      = s.pathC2X;      p.pathC2Y    = s.pathC2Y;
    p.offsetPos    = s.offsetPos;    p.offsetScale  = s.offsetScale;
    p.offsetRot    = s.offsetRot;    p.offsetTilt   = s.offsetTilt;
    p.offsetSwivel = s.offsetSwivel; p.offsetOpacity = s.offsetOpacity;
    p.offsetDefocus = s.offsetDefocus;

    // Easing is stored as the human-facing amounts, not the derived bezier
    // handles, so a preset stays readable and survives changes to the mapping.
    p.easingPreset = 1;      // Smooth
    p.easeIn       = 42.0f;
    p.easeOut      = 42.0f;
    p.anticipation = 0.0f;
    p.overshoot    = 0.0f;
    p.bounceType   = kBounceNone;
    p.bounceAmount = 35.0f;
    p.bounceCount  = 3.0f;
    p.bounceDamping = 45.0f;
    p.bounceStart  = 55.0f;
    return p;
}

PresetData PresetData::Default()
{
    PresetData d;
    d.schemaVersion    = kPresetSchemaVersion;
    d.name             = "";
    d.wholeEffect      = true;
    d.sourceClipLength = 0.0f;
    d.stageCount       = 1;
    d.filterMode       = 1;      // bilinear
    d.edgeMode         = 0;      // transparent
    d.blurEnabled      = false;
    d.shutterAngle     = 180.0f;
    d.shutterPhase     = 0.0f;
    d.blurSamples      = 16;
    d.blurAdaptive     = true;
    d.base             = BasePose::Default();
    for (int i = 0; i < kMaxStages; ++i) d.stages[i] = PresetStage::Default();
    return d;
}

////////////////////////////////////////////////////////////////////////////////
// Writing

namespace {

using json::Num;
using json::Escape;

void WriteStage(std::string& o, const PresetStage& s, const char* indent)
{
    const std::string i2 = std::string(indent) + "  ";
    const auto kv = [&](const char* k, const std::string& v, bool last = false)
    {
        o += i2 + "\"" + k + "\": " + v + (last ? "\n" : ",\n");
    };

    o += std::string(indent) + "{\n";
    kv("enabled",      s.enabled ? "true" : "false");
    kv("anchor",       Num(s.anchor));
    kv("startFrame",   Num(s.startFrame));
    kv("endFrame",     Num(s.endFrame));
    kv("scaleFrom",    Num(s.scaleFrom));
    kv("scaleTo",      Num(s.scaleTo));
    kv("scaleYFrom",   Num(s.scaleYFrom));
    kv("scaleYTo",     Num(s.scaleYTo));
    kv("linkScale",    s.linkScale ? "true" : "false");
    kv("posXFrom",     Num(s.posXFrom));
    kv("posYFrom",     Num(s.posYFrom));
    kv("posXTo",       Num(s.posXTo));
    kv("posYTo",       Num(s.posYTo));
    kv("rotFrom",      Num(s.rotFrom));
    kv("rotTo",        Num(s.rotTo));
    kv("tiltXFrom",    Num(s.tiltXFrom));
    kv("tiltXTo",      Num(s.tiltXTo));
    kv("swivelYFrom",  Num(s.swivelYFrom));
    kv("swivelYTo",    Num(s.swivelYTo));
    kv("opacityFrom",  Num(s.opacityFrom));
    kv("opacityTo",    Num(s.opacityTo));
    kv("defocusFrom",  Num(s.defocusFrom));
    kv("defocusTo",    Num(s.defocusTo));
    kv("anchorX",      Num(s.anchorX));
    kv("anchorY",      Num(s.anchorY));
    kv("pathC1X",      Num(s.pathC1X));
    kv("pathC1Y",      Num(s.pathC1Y));
    kv("pathC2X",      Num(s.pathC2X));
    kv("pathC2Y",      Num(s.pathC2Y));
    kv("offsetPos",    Num(s.offsetPos));
    kv("offsetScale",  Num(s.offsetScale));
    kv("offsetRot",    Num(s.offsetRot));
    kv("offsetTilt",   Num(s.offsetTilt));
    kv("offsetSwivel", Num(s.offsetSwivel));
    kv("offsetOpacity",Num(s.offsetOpacity));
    kv("offsetDefocus",Num(s.offsetDefocus));
    kv("easingPreset", Num(s.easingPreset));
    kv("easeIn",       Num(s.easeIn));
    kv("easeOut",      Num(s.easeOut));
    kv("anticipation", Num(s.anticipation));
    kv("overshoot",    Num(s.overshoot));
    kv("bounceType",   Num(s.bounceType));
    kv("bounceAmount", Num(s.bounceAmount));
    kv("bounceCount",  Num(s.bounceCount));
    kv("bounceDamping",Num(s.bounceDamping));
    kv("bounceStart",  Num(s.bounceStart), true);
    o += std::string(indent) + "}";
}

} // namespace

std::string ToJson(const PresetData& d)
{
    std::string o;
    o += "{\n";
    o += "  \"schemaVersion\": "    + Num(d.schemaVersion) + ",\n";
    o += "  \"name\": \""           + Escape(d.name) + "\",\n";
    o += "  \"scope\": \""          + std::string(d.wholeEffect ? "effect" : "stage") + "\",\n";
    o += "  \"sourceClipLength\": " + Num(d.sourceClipLength) + ",\n";
    o += "  \"stageCount\": "       + Num(d.stageCount) + ",\n";
    o += "  \"filterMode\": "       + Num(d.filterMode) + ",\n";
    o += "  \"edgeMode\": "         + Num(d.edgeMode) + ",\n";
    o += "  \"blurEnabled\": "      + std::string(d.blurEnabled ? "true" : "false") + ",\n";
    o += "  \"shutterAngle\": "     + Num(d.shutterAngle) + ",\n";
    o += "  \"shutterPhase\": "     + Num(d.shutterPhase) + ",\n";
    o += "  \"blurSamples\": "      + Num(d.blurSamples) + ",\n";
    o += "  \"blurAdaptive\": "     + std::string(d.blurAdaptive ? "true" : "false") + ",\n";

    // The resting pose, nested rather than flattened, so its Scale and Rotation
    // are never confused with a stage's when reading the file by eye.
    o += "  \"base\": {\n";
    o += "    \"scaleX\": "    + Num(d.base.scaleX) + ",\n";
    o += "    \"scaleY\": "    + Num(d.base.scaleY) + ",\n";
    o += "    \"linkScale\": " + std::string(d.base.linkScale ? "true" : "false") + ",\n";
    o += "    \"posX\": "      + Num(d.base.posX) + ",\n";
    o += "    \"posY\": "      + Num(d.base.posY) + ",\n";
    o += "    \"rot\": "       + Num(d.base.rot) + ",\n";
    o += "    \"tiltX\": "     + Num(d.base.tiltX) + ",\n";
    o += "    \"swivelY\": "   + Num(d.base.swivelY) + ",\n";
    o += "    \"opacity\": "   + Num(d.base.opacity) + ",\n";
    o += "    \"defocus\": "   + Num(d.base.defocus) + ",\n";
    o += "    \"anchorX\": "   + Num(d.base.anchorX) + ",\n";
    o += "    \"anchorY\": "   + Num(d.base.anchorY) + "\n";
    o += "  },\n";

    // A single-stage preset writes one entry, so the file says plainly what it
    // contains rather than carrying three unused stages.
    const int count = d.wholeEffect ? kMaxStages : 1;
    o += "  \"stages\": [\n";
    for (int i = 0; i < count; ++i)
    {
        WriteStage(o, d.stages[i], "    ");
        o += (i + 1 < count) ? ",\n" : "\n";
    }
    o += "  ]\n";
    o += "}\n";
    return o;
}

////////////////////////////////////////////////////////////////////////////////
// Reading
//
// The reader itself lives in Json.h, shared with the preferences file. What is
// here is only the mapping from keys to this schema.

namespace {

using json::Fields;
using json::Reader;
using json::ReadFlatObject;
using json::FieldNum;
using json::FieldBool;
using json::FieldStr;

PresetStage StageFromFields(const Fields& f)
{
    PresetStage s = PresetStage::Default();
    s.enabled       = FieldBool(f, "enabled", s.enabled);
    s.anchor        = static_cast<int>(FieldNum(f, "anchor", s.anchor));
    s.startFrame    = static_cast<float>(FieldNum(f, "startFrame", s.startFrame));
    s.endFrame      = static_cast<float>(FieldNum(f, "endFrame", s.endFrame));
    s.scaleFrom     = static_cast<float>(FieldNum(f, "scaleFrom", s.scaleFrom));
    s.scaleTo       = static_cast<float>(FieldNum(f, "scaleTo", s.scaleTo));
    s.scaleYFrom    = static_cast<float>(FieldNum(f, "scaleYFrom", s.scaleYFrom));
    s.scaleYTo      = static_cast<float>(FieldNum(f, "scaleYTo", s.scaleYTo));
    s.linkScale     = FieldBool(f, "linkScale", s.linkScale);
    s.posXFrom      = static_cast<float>(FieldNum(f, "posXFrom", s.posXFrom));
    s.posYFrom      = static_cast<float>(FieldNum(f, "posYFrom", s.posYFrom));
    s.posXTo        = static_cast<float>(FieldNum(f, "posXTo", s.posXTo));
    s.posYTo        = static_cast<float>(FieldNum(f, "posYTo", s.posYTo));
    s.rotFrom       = static_cast<float>(FieldNum(f, "rotFrom", s.rotFrom));
    s.rotTo         = static_cast<float>(FieldNum(f, "rotTo", s.rotTo));
    s.tiltXFrom     = static_cast<float>(FieldNum(f, "tiltXFrom", s.tiltXFrom));
    s.tiltXTo       = static_cast<float>(FieldNum(f, "tiltXTo", s.tiltXTo));
    s.swivelYFrom   = static_cast<float>(FieldNum(f, "swivelYFrom", s.swivelYFrom));
    s.swivelYTo     = static_cast<float>(FieldNum(f, "swivelYTo", s.swivelYTo));
    s.opacityFrom   = static_cast<float>(FieldNum(f, "opacityFrom", s.opacityFrom));
    s.opacityTo     = static_cast<float>(FieldNum(f, "opacityTo", s.opacityTo));
    s.defocusFrom   = static_cast<float>(FieldNum(f, "defocusFrom", s.defocusFrom));
    s.defocusTo     = static_cast<float>(FieldNum(f, "defocusTo", s.defocusTo));
    s.anchorX       = static_cast<float>(FieldNum(f, "anchorX", s.anchorX));
    s.anchorY       = static_cast<float>(FieldNum(f, "anchorY", s.anchorY));
    s.pathC1X       = static_cast<float>(FieldNum(f, "pathC1X", s.pathC1X));
    s.pathC1Y       = static_cast<float>(FieldNum(f, "pathC1Y", s.pathC1Y));
    s.pathC2X       = static_cast<float>(FieldNum(f, "pathC2X", s.pathC2X));
    s.pathC2Y       = static_cast<float>(FieldNum(f, "pathC2Y", s.pathC2Y));
    s.offsetPos     = static_cast<float>(FieldNum(f, "offsetPos",     s.offsetPos));
    s.offsetScale   = static_cast<float>(FieldNum(f, "offsetScale",   s.offsetScale));
    s.offsetRot     = static_cast<float>(FieldNum(f, "offsetRot",     s.offsetRot));
    s.offsetTilt    = static_cast<float>(FieldNum(f, "offsetTilt",    s.offsetTilt));
    s.offsetSwivel  = static_cast<float>(FieldNum(f, "offsetSwivel",  s.offsetSwivel));
    s.offsetOpacity = static_cast<float>(FieldNum(f, "offsetOpacity", s.offsetOpacity));
    s.offsetDefocus = static_cast<float>(FieldNum(f, "offsetDefocus", s.offsetDefocus));
    s.easingPreset  = static_cast<int>(FieldNum(f, "easingPreset", s.easingPreset));
    s.easeIn        = static_cast<float>(FieldNum(f, "easeIn", s.easeIn));
    s.easeOut       = static_cast<float>(FieldNum(f, "easeOut", s.easeOut));
    s.anticipation  = static_cast<float>(FieldNum(f, "anticipation", s.anticipation));
    s.overshoot     = static_cast<float>(FieldNum(f, "overshoot", s.overshoot));
    s.bounceType    = static_cast<int>(FieldNum(f, "bounceType", s.bounceType));
    s.bounceAmount  = static_cast<float>(FieldNum(f, "bounceAmount", s.bounceAmount));
    s.bounceCount   = static_cast<float>(FieldNum(f, "bounceCount", s.bounceCount));
    s.bounceDamping = static_cast<float>(FieldNum(f, "bounceDamping", s.bounceDamping));
    s.bounceStart   = static_cast<float>(FieldNum(f, "bounceStart", s.bounceStart));
    return s;
}

} // namespace

bool FromJson(const std::string& json, PresetData& out, std::string& error)
{
    // Built into a local and only copied out on success, so a failed parse
    // cannot leave the caller holding a half-populated preset.
    PresetData d = PresetData::Default();

    Reader r(json);
    if (r.eof()) { error = "the file is empty"; return false; }
    if (!r.expect('{')) { error = r.err; return false; }

    bool sawStages = false;

    for (;;)
    {
        if (r.peek() == '}') { ++r.i; break; }

        std::string key;
        if (!r.readString(key)) { error = r.err; return false; }
        if (!r.expect(':'))     { error = r.err; return false; }

        if (key == "stages")
        {
            if (!r.expect('[')) { error = r.err; return false; }
            int n = 0;
            if (r.peek() == ']') ++r.i;
            else for (;;)
            {
                Fields f;
                if (!ReadFlatObject(r, f)) { error = r.err; return false; }
                if (n < kMaxStages) d.stages[n] = StageFromFields(f);
                ++n;

                r.skipWs();
                if (r.peek() == ',') { ++r.i; continue; }
                if (r.peek() == ']') { ++r.i; break; }
                error = "expected ',' or ']' in stages at offset " + std::to_string(r.i);
                return false;
            }
            sawStages = true;
        }
        else if (key == "base")
        {
            Fields f;
            if (!ReadFlatObject(r, f)) { error = r.err; return false; }

            BasePose& b = d.base;
            b.scaleX    = static_cast<float>(FieldNum(f, "scaleX", b.scaleX));
            b.scaleY    = static_cast<float>(FieldNum(f, "scaleY", b.scaleY));
            b.linkScale = FieldBool(f, "linkScale", b.linkScale);
            b.posX      = static_cast<float>(FieldNum(f, "posX", b.posX));
            b.posY      = static_cast<float>(FieldNum(f, "posY", b.posY));
            b.rot       = static_cast<float>(FieldNum(f, "rot", b.rot));
            b.tiltX     = static_cast<float>(FieldNum(f, "tiltX", b.tiltX));
            b.swivelY   = static_cast<float>(FieldNum(f, "swivelY", b.swivelY));
            b.opacity   = static_cast<float>(FieldNum(f, "opacity", b.opacity));
            b.defocus   = static_cast<float>(FieldNum(f, "defocus", b.defocus));
            b.anchorX   = static_cast<float>(FieldNum(f, "anchorX", b.anchorX));
            b.anchorY   = static_cast<float>(FieldNum(f, "anchorY", b.anchorY));
        }
        else
        {
            r.skipWs();
            const size_t valueStart = r.i;
            if (!r.skipValue()) { error = r.err; return false; }
            const std::string raw = json.substr(valueStart, r.i - valueStart);

            Fields one; one[key] = raw;
            if      (key == "schemaVersion")    d.schemaVersion    = static_cast<int>(FieldNum(one, key.c_str(), d.schemaVersion));
            else if (key == "name")             d.name             = FieldStr(one, key.c_str(), d.name);
            else if (key == "scope")            d.wholeEffect      = (FieldStr(one, key.c_str(), "effect") != "stage");
            else if (key == "sourceClipLength") d.sourceClipLength = static_cast<float>(FieldNum(one, key.c_str(), d.sourceClipLength));
            else if (key == "stageCount")       d.stageCount       = static_cast<int>(FieldNum(one, key.c_str(), d.stageCount));
            else if (key == "filterMode")       d.filterMode       = static_cast<int>(FieldNum(one, key.c_str(), d.filterMode));
            else if (key == "edgeMode")         d.edgeMode         = static_cast<int>(FieldNum(one, key.c_str(), d.edgeMode));
            else if (key == "blurEnabled")      d.blurEnabled      = FieldBool(one, key.c_str(), d.blurEnabled);
            else if (key == "shutterAngle")     d.shutterAngle     = static_cast<float>(FieldNum(one, key.c_str(), d.shutterAngle));
            else if (key == "shutterPhase")     d.shutterPhase     = static_cast<float>(FieldNum(one, key.c_str(), d.shutterPhase));
            else if (key == "blurSamples")      d.blurSamples      = static_cast<int>(FieldNum(one, key.c_str(), d.blurSamples));
            else if (key == "blurAdaptive")     d.blurAdaptive     = FieldBool(one, key.c_str(), d.blurAdaptive);
            // anything else: an unknown key from a newer build, ignored.
        }

        r.skipWs();
        if (r.peek() == ',') { ++r.i; continue; }
        if (r.peek() == '}') { ++r.i; break; }
        error = "expected ',' or '}' at offset " + std::to_string(r.i);
        return false;
    }

    if (!sawStages) { error = "no \"stages\" array -- this is not a Multi Transform preset"; return false; }

    // Guard against a file that would otherwise silently disable everything.
    if (d.stageCount < 1)          d.stageCount = 1;
    if (d.stageCount > kMaxStages) d.stageCount = kMaxStages;

    out = d;
    return true;
}

////////////////////////////////////////////////////////////////////////////////
// Rescaling

void RescaleTiming(PresetData& d, float targetClipLength)
{
    // Scaling by a guessed factor would quietly mis-time everything, so an
    // unknown length on either side means leave the values exactly alone.
    if (!(d.sourceClipLength > 0.0f) || !(targetClipLength > 0.0f)) return;

    const float k = targetClipLength / d.sourceClipLength;

    for (int i = 0; i < kMaxStages; ++i)
    {
        PresetStage& s = d.stages[i];

        // A Stretch stage stores percentages and is already proportional to
        // whatever clip it lands on. Scaling it here would apply the ratio a
        // second time and break the one anchor built to be length-independent.
        if (s.anchor == kAnchorStretch) continue;

        const float start = s.startFrame * k;
        float       end   = s.endFrame   * k;

        // Preserve the direction of the span while enforcing a floor of one
        // frame, so a short punch does not collapse into an instant cut.
        const float span = end - start;
        if (std::fabs(span) < 1.0f) end = start + (span < 0.0f ? -1.0f : 1.0f);

        s.startFrame = start;
        s.endFrame   = end;

        // Channel offsets are in the same frame units as start and end, so they
        // scale by the same ratio -- a fade that trailed its move by a tenth of
        // the clip goes on trailing it by a tenth of the new clip. Left alone
        // they would become a different *proportion* of the move, which is
        // exactly the mis-timing this function exists to avoid. No one-frame
        // floor here: zero is the common value and must stay exactly zero.
        s.offsetPos     *= k;
        s.offsetScale   *= k;
        s.offsetRot     *= k;
        s.offsetTilt    *= k;
        s.offsetSwivel  *= k;
        s.offsetOpacity *= k;
        s.offsetDefocus *= k;
    }

    d.sourceClipLength = targetClipLength;
}

namespace {

constexpr float kTiny = 1e-4f;

/// a / b, or @p fallback when b is too close to zero to divide by.
float Ratio(float a, float b, float fallback)
{
    return std::fabs(b) > kTiny ? a / b : fallback;
}

/// Time-reverse the easing curve in place.
///
/// The curve is cubic-bezier(x1, y1, x2, y2) with x1 = easeIn, x2 = 1 - easeOut,
/// y1 = -anticipation, y2 = 1 + overshoot (all scaled; see MakeEasing). Played
/// backwards, f'(t) = 1 - f(1 - t), which is the bezier with control points
/// (1 - x2, 1 - y2) and (1 - x1, 1 - y1): exactly the two pairs swapped.
void ReverseEasing(PresetStage& s)
{
    const float easeIn = s.easeIn,       easeOut   = s.easeOut;
    const float antic  = s.anticipation, overshoot = s.overshoot;
    s.easeIn       = easeOut;
    s.easeOut      = easeIn;
    s.anticipation = overshoot;
    s.overshoot    = antic;

    // A bounce rings out after the move lands; reversed, it would have to ring
    // *before* the move starts, which the engine cannot express. The nearest
    // shape it can is an anticipation -- a pull back before leaving.
    if (s.bounceType != kBounceNone)
    {
        // While bouncing the engine ignores overshoot in the approach, so the
        // value swapped into anticipation above never played; use the bounce.
        float a = std::fabs(s.bounceAmount);
        if (a > 100.0f) a = 100.0f;
        s.anticipation = a;
        s.bounceType   = kBounceNone;
    }

    // Name the curve after a preset only if one now matches it exactly; any
    // other shape is Custom, which is what hand-made values are anyway.
    s.easingPreset = kEasingCustom;
    for (int p = kEasingLinear; p < kEasingCustom; ++p)
    {
        const EasingPresetValues v = PresetValues(p);
        if (v.bounceType == kBounceNone
            && std::fabs(v.easeIn - s.easeIn) < kTiny && std::fabs(v.easeOut - s.easeOut) < kTiny
            && std::fabs(v.anticipation - s.anticipation) < kTiny
            && std::fabs(v.overshoot - s.overshoot) < kTiny)
        {
            s.easingPreset = p;
            break;
        }
    }
}

} // namespace

PresetStage MakeOutStage(const PresetStage& in, OutStageMode mode)
{
    const bool cont = (mode == kOutContinue);
    PresetStage o = in;
    o.enabled = true;

    // --- Timing: mirrored across the clip -------------------------------------
    switch (in.anchor)
    {
        case kAnchorClipStart:
        case kAnchorClipEnd:
            // Clip Start s..e and Clip End -e..-s are mirror images.
            o.anchor     = (in.anchor == kAnchorClipStart) ? kAnchorClipEnd : kAnchorClipStart;
            o.startFrame = -in.endFrame;
            o.endFrame   = -in.startFrame;
            break;
        case kAnchorStretch:
            o.startFrame = 100.0f - in.endFrame;
            o.endFrame   = 100.0f - in.startFrame;
            break;
        default:   // Timeline: absolute frames cannot be mirrored without the clip
        {
            const float dur = in.endFrame > in.startFrame ? in.endFrame - in.startFrame : 0.0f;
            o.anchor     = kAnchorClipEnd;
            o.startFrame = -dur;
            o.endFrame   = 0.0f;
            break;
        }
    }

    // A channel that trailed by d frames on the way in leads by d on the way out.
    o.offsetPos     = -in.offsetPos;
    o.offsetScale   = -in.offsetScale;
    o.offsetRot     = -in.offsetRot;
    o.offsetTilt    = -in.offsetTilt;
    o.offsetSwivel  = -in.offsetSwivel;
    o.offsetOpacity = -in.offsetOpacity;
    o.offsetDefocus = -in.offsetDefocus;

    // --- Poses: from neutral, by the difference -------------------------------
    // Additive channels: reverse goes back by B - A, continue goes on by it.
    const auto add = [cont](float a, float b) { return cont ? b - a : a - b; };
    // Scale multiplies. Continuing a move that starts from nothing has no
    // ratio to continue, so it reverses instead.
    const auto mul = [cont](float a, float b) {
        if (cont && std::fabs(a) > kTiny) return b / a;
        return Ratio(a, b, a);
    };

    o.posXFrom = 0.0f;  o.posXTo = add(in.posXFrom, in.posXTo);
    o.posYFrom = 0.0f;  o.posYTo = add(in.posYFrom, in.posYTo);
    o.rotFrom     = 0.0f;  o.rotTo     = add(in.rotFrom,     in.rotTo);
    o.tiltXFrom   = 0.0f;  o.tiltXTo   = add(in.tiltXFrom,   in.tiltXTo);
    o.swivelYFrom = 0.0f;  o.swivelYTo = add(in.swivelYFrom, in.swivelYTo);
    o.scaleFrom   = 1.0f;  o.scaleTo   = mul(in.scaleFrom,  in.scaleTo);
    o.scaleYFrom  = 1.0f;  o.scaleYTo  = mul(in.scaleYFrom, in.scaleYTo);

    // Opacity multiplies and blur adds between stages; both always reverse.
    float opacity = 100.0f * Ratio(in.opacityFrom, in.opacityTo, in.opacityFrom * 0.01f);
    o.opacityFrom = 100.0f;
    o.opacityTo   = opacity < 0.0f ? 0.0f : (opacity > 100.0f ? 100.0f : opacity);
    const float blur = in.defocusFrom - in.defocusTo;
    o.defocusFrom = 0.0f;
    o.defocusTo   = blur > 0.0f ? blur : 0.0f;

    // --- Motion path ----------------------------------------------------------
    // Handles are offsets from the 1/3 and 2/3 points of the straight line, so
    // walking the same curve backwards swaps them; reflecting it through the
    // end point (continue) also negates them.
    const float c1x = in.pathC1X, c1y = in.pathC1Y, c2x = in.pathC2X, c2y = in.pathC2Y;
    const float k = cont ? -1.0f : 1.0f;
    o.pathC1X = k * c2x;  o.pathC1Y = k * c2y;
    o.pathC2X = k * c1x;  o.pathC2Y = k * c1y;

    ReverseEasing(o);
    return o;
}

bool SameStage(const PresetStage& a, const PresetStage& b)
{
    const float fa[] = { a.startFrame, a.endFrame, a.scaleFrom, a.scaleTo, a.scaleYFrom, a.scaleYTo,
                         a.posXFrom, a.posYFrom, a.posXTo, a.posYTo, a.rotFrom, a.rotTo,
                         a.tiltXFrom, a.tiltXTo, a.swivelYFrom, a.swivelYTo, a.opacityFrom,
                         a.opacityTo, a.defocusFrom, a.defocusTo, a.anchorX, a.anchorY,
                         a.pathC1X, a.pathC1Y, a.pathC2X, a.pathC2Y, a.offsetPos, a.offsetScale,
                         a.offsetRot, a.offsetTilt, a.offsetSwivel, a.offsetOpacity,
                         a.offsetDefocus, a.easeIn, a.easeOut, a.anticipation, a.overshoot,
                         a.bounceAmount, a.bounceCount, a.bounceDamping, a.bounceStart };
    const float fb[] = { b.startFrame, b.endFrame, b.scaleFrom, b.scaleTo, b.scaleYFrom, b.scaleYTo,
                         b.posXFrom, b.posYFrom, b.posXTo, b.posYTo, b.rotFrom, b.rotTo,
                         b.tiltXFrom, b.tiltXTo, b.swivelYFrom, b.swivelYTo, b.opacityFrom,
                         b.opacityTo, b.defocusFrom, b.defocusTo, b.anchorX, b.anchorY,
                         b.pathC1X, b.pathC1Y, b.pathC2X, b.pathC2Y, b.offsetPos, b.offsetScale,
                         b.offsetRot, b.offsetTilt, b.offsetSwivel, b.offsetOpacity,
                         b.offsetDefocus, b.easeIn, b.easeOut, b.anticipation, b.overshoot,
                         b.bounceAmount, b.bounceCount, b.bounceDamping, b.bounceStart };
    for (std::size_t i = 0; i < sizeof(fa) / sizeof(fa[0]); ++i)
        if (std::fabs(fa[i] - fb[i]) > kTiny) return false;
    return a.enabled == b.enabled && a.anchor == b.anchor && a.linkScale == b.linkScale
        && a.easingPreset == b.easingPreset && a.bounceType == b.bounceType;
}

} // namespace mtx
