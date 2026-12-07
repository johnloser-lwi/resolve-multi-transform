#pragma once

// Preset serialisation.
//
// Deliberately free of any OFX dependency, like ClipRange.h, so the schema and
// the timing rules can be unit tested without a host. A preset that silently
// mis-times an animation is far worse than one that refuses to load, so the
// parser is strict and the rescaling rules are pinned by tests.

#include <string>

#include "AnimEngine.h"

namespace mtx {

/** Bumped only when the schema changes incompatibly. Unknown keys are ignored
 *  and missing ones fall back to defaults, so most additions need no bump. */
constexpr int kPresetSchemaVersion = 1;

/** @brief One stage's worth of a preset: everything except derived values. */
struct PresetStage
{
    bool  enabled;
    int   anchor;            ///< TimingAnchor
    float startFrame, endFrame;

    float scaleFrom, scaleTo;
    float scaleYFrom, scaleYTo;
    bool  linkScale;
    float posXFrom, posYFrom, posXTo, posYTo;
    float rotFrom, rotTo;
    float tiltXFrom, tiltXTo;
    float swivelYFrom, swivelYTo;
    float opacityFrom, opacityTo;
    float defocusFrom, defocusTo;   ///< blur radius, pixels
    float anchorX, anchorY;
    float pathC1X, pathC1Y, pathC2X, pathC2Y;

    /// Per-channel timing offsets, in the stage's own frame units. Absent from
    /// files written before they existed, in which case they default to zero --
    /// every channel on the stage's own clock, exactly the old behaviour.
    float offsetPos, offsetScale, offsetRot;
    float offsetTilt, offsetSwivel, offsetOpacity;
    float offsetDefocus;

    int   easingPreset;
    float easeIn, easeOut, anticipation, overshoot;
    int   bounceType;
    float bounceAmount, bounceCount, bounceDamping, bounceStart;

    static PresetStage Default();
};

/** @brief A saved setup: the whole effect, or a single stage. */
struct PresetData
{
    int         schemaVersion;
    std::string name;

    /// false means the file holds one stage, to be loaded into the active one.
    bool  wholeEffect;

    /// Length of the clip this was authored on, in frames, or 0 if the host did
    /// not report it. Only needed by RescaleTiming.
    float sourceClipLength;

    // Globals -- meaningful only when wholeEffect is true.
    int   stageCount;
    int   filterMode;
    int   edgeMode;
    bool  blurEnabled;
    float shutterAngle, shutterPhase;
    int   blurSamples;
    bool  blurAdaptive;

    /// The resting pose. Also a global, so a single-stage preset leaves it alone
    /// -- a reusable "punch in" should not drag someone else's framing with it.
    BasePose base;

    /// For a single-stage preset only stages[0] is populated.
    PresetStage stages[kMaxStages];

    static PresetData Default();
};

/** @brief Serialise to JSON. Round-trips exactly through FromJson. */
std::string ToJson(const PresetData& data);

/** @brief Parse JSON produced by ToJson.
 *
 * Strict: on any parse failure this returns false with a message and leaves
 * @p out untouched, rather than applying a partially-read preset.
 *
 * Missing keys resolve to defaults rather than to whatever the caller already
 * had, so loading the same preset twice from different starting states gives
 * the same result. Unknown keys are ignored, so a file written by a newer build
 * still loads.
 */
bool FromJson(const std::string& json, PresetData& out, std::string& error);

/** @brief Scale frame-based stage timings to a different clip length.
 *
 * Applies only to anchors measured in frames. A Stretch stage is stored as
 * percentages and is therefore already proportional -- rescaling it would apply
 * the length ratio a second time and break precisely the case it exists for.
 *
 * A no-op when either length is unknown or non-positive: scaling by a guessed
 * factor would quietly mis-time everything, and leaving the values alone is the
 * honest failure. Durations are clamped to at least one frame so that a short
 * punch on a long clip does not collapse into a zero-length instant cut when
 * moved to a short one.
 */
void RescaleTiming(PresetData& data, float targetClipLength);

/** How an out animation is made from a copied stage. */
enum OutStageMode
{
    kOutReverse  = 0,   ///< play the copied move backwards
    kOutContinue = 1    ///< carry the copied move on, out of frame
};

/** @brief An out animation made from a copied stage -- usually an intro.
 *
 * Meant for a LATER stage than the one copied. Stages compose, and a stage
 * holds its end pose once it has finished, so the out stage does not repeat
 * the intro's poses: it starts from neutral (no change) and moves by the
 * difference, on top of wherever the intro left the image.
 *
 *  - kOutReverse:  ends where the intro began -- position, rotation, tilt and
 *    swivel by A - B, scale and opacity by A / B, blur by A - B.
 *  - kOutContinue: carries the move on by the same amount again -- position,
 *    rotation, tilt and swivel by B - A, scale by B / A (by A / B instead when
 *    A is zero: a grow-from-nothing continues as a shrink back to nothing).
 *    Opacity and blur reverse, so a fade-in becomes a fade-out.
 *
 * Exact when the intro ends on a neutral pose (scale 1, no rotation, tilt or
 * swivel), which is what an intro normally does; otherwise the intro's end
 * scale and rotation also act on the out stage's movement.
 *
 * Also, for both modes:
 *  - The easing curve is reversed in time, exactly: Ease In <-> Ease Out and
 *    Anticipation <-> Overshoot swap. A bounce cannot be reversed (the engine
 *    only bounces at the end of a move) and becomes an anticipation of the
 *    same strength. The preset name follows when a preset matches the new
 *    values (Ease In <-> Ease Out, Linear, Smooth), otherwise Custom.
 *  - The motion path is reversed (handles swapped), and for Continue also
 *    reflected through the end point (swapped and negated), so the path leaves
 *    along the direction the intro arrived in.
 *  - The timing is mirrored across the clip: Clip Start 0..24 becomes Clip End
 *    -24..0, ending on the clip's last frame; a Stretch 10..30 % becomes
 *    70..90 %. A Timeline-anchored stage keeps its length and ends on the clip's
 *    last frame. Per-channel offsets are mirrored with it.
 *  - The stage is enabled; the pivot (anchor point) and Link Scale are kept.
 */
PresetStage MakeOutStage(const PresetStage& in, OutStageMode mode);

/** @brief Whether two stages hold the same values -- used to tell when the
 *  active stage is the one on the clipboard. */
bool SameStage(const PresetStage& a, const PresetStage& b);

} // namespace mtx
