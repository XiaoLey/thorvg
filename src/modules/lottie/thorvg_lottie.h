#ifndef _THORVG_LOTTIE_H_
#define _THORVG_LOTTIE_H_

#include "thorvg.h"

namespace tvg
{

/**
 * @brief Describes the current state of a Lottie audio layer.
 *
 * This structure is provided to the audio resolver callback and contains
 * the information required to synchronize audio playback with the animation
 * timeline. Applications are responsible for managing audio playback using
 * their own audio engine.
 *
 * Example:
 * @code
 * animation->resolver([](const LottieAudioResolver& info, void*) {
 *     if (info.active) {
 *         // Start or seek playback of info.src.
 *     } else {
 *         // Stop playback of info.src.
 *     }
 * }, nullptr);
 * @endcode
 *
 * @see LottieAnimation::resolver()
 *
 * @note Experimental API
 */
struct LottieAudioResolver
{
    const char* src;         ///< Audio source: a file path/URL or embedded raw bytes.
    const char* mimeType;    ///< MIME type string; valid when @c embedded; may be @c nullptr.
    uint32_t    size;        ///< Embedded data size in bytes; valid when @c embedded.
    float       offset;      ///< Position within the audio file in seconds; valid when @c active.
    float       volume;      ///< Volume [0, 100]; valid when @c active.
    bool        active;      ///< @c true while the layer is within its playback range.
    bool        embedded;    ///< @c true if @p src points to embedded audio data; @c false if it is a file path or URL.
};

/**
 * @class LottieAnimation
 *
 * @brief The LottieAnimation class enables control of advanced Lottie features.
 *
 * This class extends the Animation and has additional interfaces.
 *
 * @see Animation
 * 
 * @since 0.15
 */
struct TVG_API LottieAnimation final : Animation
{
    ~LottieAnimation() override;

    enum class Issue : uint8_t { ParseFailure, UnsupportedEffect, ExpressionError, BudgetExceeded, Cancelled, Truncated, MissingMember, TypeMismatch, DependencyCycle };

    struct Diagnostic
    {
        Issue code;
        int32_t layer;        ///< Layer index, or -1.
        int32_t index;        ///< Effect or property index.
        int32_t type;         ///< Raw effect type or internal property type.
        float frame;          ///< Requested frame relative to the animation.
        uint32_t composition; ///< Composition identifier (name hash).
    };

    /** Quality contract for policy driven embedded images. Preview may lower
     *  density to satisfy a budget and reports that in ImageReport::issue.
     *  Exact never substitutes a lower density for a successful result. */
    enum class ImageQuality : uint8_t {Preview, Exact};

    /** Per-request result. None, CacheHit and Degraded are informational.
     *  All other values make the frame incomplete. */
    enum class ImageIssue : uint8_t {None, CacheHit, Degraded, Corrupt, BudgetExceeded, Cancelled, DeviceLimit, Unsupported};

    /** Optional, instance-local policy for embedded Lottie images.
     *  It must be installed before picture()->load() to affect first decode.
     *  width/height are the final physical canvas dimensions (DPR included).
     *  The root map is width/loaderWidth by height/loaderHeight; transform is
     *  an additional affine transform on that physical canvas. visible is an
     *  optional non-empty physical-pixel crop intersecting the full canvas.
     *  Budgets are bytes. imageBudget bounds one decoded resource, totalBudget
     *  and deviceBudget bound resident CPU and device texture bytes, and
     *  temporaryBudget bounds one decoder's transient workspace. A zero
     *  maxTextureSize selects 16384. Tiling requires at least three texels
     *  per edge and supports up to 65536 tiles per request. Disable with a
     *  policy whose enabled is false. */
    struct ImagePolicy
    {
        uint32_t width = 0;
        uint32_t height = 0;
        ImageQuality quality = ImageQuality::Exact;
        uint64_t imageBudget = uint64_t(256) << 20;
        uint64_t totalBudget = uint64_t(256) << 20;
        uint64_t deviceBudget = uint64_t(256) << 20;
        uint64_t temporaryBudget = uint64_t(16) << 20;
        uint32_t maxTextureSize = 16384;
        Matrix transform = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        Region visible = {};
        bool enabled = true;
    };

    /** One entry is kept for each resource/layer request touched by the most
     *  recent update. asset is the Lottie asset identifier, layer its layer
     *  index, and frame the requested animation frame. requestedWidth/Height
     *  are the full ideal density grid. decodedWidth/Height are the grid
     *  actually chosen (lower after Preview degradation). regionX/Y/Width/Height
     *  identify the subset backed by pixels; bytes counts those pixels with
     *  tile overlap. columns*rows gives the texture split. temporaryPeak is
     *  the transient decoder/staging peak in bytes for a new decode, zero on
     *  a cache hit. */
    struct ImageReport
    {
        uint32_t asset = 0;
        int32_t layer = -1;
        float frame = 0;
        uint32_t requestedWidth = 0;
        uint32_t requestedHeight = 0;
        uint32_t decodedWidth = 0;
        uint32_t decodedHeight = 0;
        uint32_t regionX = 0;       ///< Decoded region origin in the decoded grid.
        uint32_t regionY = 0;
        uint32_t regionWidth = 0;   ///< Decoded region extent (includes tile/filter overlap).
        uint32_t regionHeight = 0;
        uint32_t columns = 0;
        uint32_t rows = 0;
        uint64_t bytes = 0;
        uint64_t temporaryPeak = 0;
        ImageIssue issue = ImageIssue::None;
    };

    /** Installs or replaces the per-animation image policy. Parameters are
     *  validated synchronously and invalid input leaves the previous policy
     *  untouched. Calling it after load waits for pending work, keeps private
     *  variants whose grid, coverage and limits remain compatible, and
     *  evaluates the current frame again. An identical request can reuse
     *  a complete image-only frame when all its inputs are unchanged.
     *  Failed and degraded requests are always retried.
     *  Static PNG (all standard color types/depths, non-interlaced) and
     *  baseline/progressive JPEG are covered. Other embedded formats and
     *  external resolver paths are reported as Unsupported rather than
     *  silently materialized; legacy loading when disabled remains unchanged.
     *  The caller sizes the animation picture to the same physical width and
     *  height as the policy, as in this document's usage example. */
    Result imagePolicy(const ImagePolicy& policy) noexcept;

    /** Returns the number of reports from the last completed update. */
    uint32_t imageReports() const noexcept;

    /** Copies a report by index. Calls after canvas update/sync observe that
     *  frame; pending loader work is not started by this query. */
    bool imageReport(uint32_t index, ImageReport& out) const noexcept;

    /** Summarizes the last completed update: Success when all images met the
     *  policy; FailedAllocation for a budget/device limit, InsufficientCondition
     *  for cancellation, NonSupport for an uncovered format, SystemError for a
     *  corrupt image, or InsufficientCondition when no animation is loaded.
     *  Preview degradation is informational and returns Success. */
    Result imageResult() const noexcept;

    /** Copies one of up to 32 current diagnostics, starting at zero. Waits for
     * pending loading/evaluation. Query before the next seek or load. Copies
     * remain valid independently. Check load and Canvas results separately.
     * A failed synchronous load may leave no loader and no diagnostic. */
    bool diagnostic(uint32_t index, Diagnostic& out) noexcept;

    /** Requests interruption of pending JS evaluation. May be called from
     * another thread while the loaded picture and its loader remain alive.
     * Do not race with load or destruction. This is not a security sandbox.
     * Run untrusted input only in a resource-limited host process. */
    Result cancelExpressions() noexcept;

    /**
    * @brief Specifies a segment by marker. 
    * 
    * Markers are used to control animation playback by specifying start and end points, 
    * eliminating the need to know the exact frame numbers.
    * Generally, markers are designated at the design level, 
    * meaning the callers must know the marker name in advance to use it.
    *
    * @param[in] marker The name of the segment marker.
    *
    * @retval Result::InsufficientCondition If the animation is not loaded.
    * @retval Result::NonSupport When it's not animatable.
    *
    * @note If a @c marker is specified, the previously set segment will be disregarded.
    * @note Set @c nullptr to reset the specified segment.
    * @see Animation::segment(float begin, float end)
    * @since 1.0
    */
    Result segment(const char* marker) noexcept;

    /**
     * @deprecated Use tween(float), tweenTo(float)
     */
    TVG_DEPRECATED Result tween(float from, float to, float progress) noexcept;

    /**
     * @brief Sets the target frame for dynamic tweening.
     *
     * This method starts a dynamic interpolation from the current animation frame
     * toward @p to. Use tween(float progress) to update the interpolation progress.
     *
     * @param[in] to The target frame number of the interpolation.
     *
     * @retval Result::InsufficientCondition If the animation is not loaded.
     *
     * @note The dynamic tweening set by this method is discarded when @ref Animation::frame()
     *       or @ref LottieAnimation::tween(float,float,float) is called.
     *
     * @see tween(float)
     * @since 1.2
     */
    Result tweenTo(float to) noexcept;

    /**
     * @brief Updates the current tween toward the target frame.
     *
     * This method advances the interpolation started by tweenTo() using the
     * given @p progress value.
     *
     * @param[in] progress The current progress of the interpolation (range: 0.0 to 1.0).
     *
     * @retval Result::InsufficientCondition If the animation is not loaded.
     * @retval Result::InsufficientCondition If @ref tweenTo() has not been called.
     *
     * @see tweenTo()
     * @since 1.2
     */
    Result tween(float progress) noexcept;

    /**
     * @brief Gets the marker count of the animation.
     *
     * @retval The count of the markers, zero if there is no marker.
     * 
     * @see LottieAnimation::marker()
     * @since 1.0
     */
    uint32_t markersCnt() noexcept;

    /**
     * @deprecated see marker(uint32_t, float*, float*)
     */
    TVG_DEPRECATED const char* marker(uint32_t idx) noexcept;

    /**
     * @brief Retrieves the name and frame range of a marker by index.
     *
     * @param[in] idx The zero-based index of the animation marker.
     * @param[out] begin Pointer to receive the marker's starting frame.
     *                   Pass @c nullptr if the value is not required.
     * @param[out] end Pointer to receive the marker's ending frame.
     *                 Pass @c nullptr if the value is not required.
     *
     * @return The name of the marker on success, or @c nullptr otherwise.
     *
     * @see LottieAnimation::markersCnt()
     * @since 1.1
     */
    const char* marker(uint32_t idx, float* begin, float* end) noexcept;

    /**
     * @brief Creates a new slot based on the given Lottie slot data.
     *
     * This function parses the provided JSON-formatted slot data and generates
     * a new slot for animation control. The returned slot ID can be used to apply
     * or delete the slot later.
     *
     * @param[in] slot A JSON string representing the Lottie slot data.
     *
     * @return A unique, non-zero slot ID on success. Returns @c 0 if the slot generation fails.
     *
     * @see apply(uint32_t id)
     * @see del(uint32_t id)
     *
     * @since 1.0
     */
    uint32_t gen(const char* slot) noexcept;

    /**
     * @brief Applies a previously generated slot to the animation.
     *
     * This function applies the animation parameters defined by a slot.
     * If the provided slot ID is 0, all previously applied slots will be reset.
     *
     * @param[in] id The ID of the slot to apply. Use 0 to reset all slots.
     *
     * @retval Result::InvalidArguments If the animation is not loaded or the slot ID is invalid.
     *
     * @see gen(const char* slot)
     *
     * @since 1.0
     */
    Result apply(uint32_t id) noexcept;

    /**
     * @brief Deletes a previously generated slot.
     *
     * This function removes a slot by its ID.
     *
     * @param[in] id The ID of the slot to delete. Retrieve the ID from gen().
     *
     * @retval Result::InvalidArguments If the animation is not loaded or the slot ID is invalid.
     *
     * @note This function should be paired with gen.
     * @see gen(const char* slot)
     *
     * @since 1.0
     */
    Result del(uint32_t id) noexcept;

    /**
     * @brief Sets the quality level for Lottie effects.
     *
     * This function controls the rendering quality of effects like blur, shadows, etc.
     * Lower values prioritize performance while higher values prioritize quality.
     *
     * @param[in] value The quality level (0-100). 0 represents lowest quality/best performance,
     *                  100 represents highest quality/lowest performance, the initial value is 50.
     *
     * @retval Result::InsufficientCondition If the animation is not loaded.
     *
     * @since 1.0
     */
    Result quality(uint8_t value) noexcept;

    /**
     * @brief Sets the audio resolver callback for Lottie audio layers.
     *
     * The resolver is invoked whenever the playback state of an audio layer changes.
     * It allows applications to synchronize audio playback with the animation timeline.
     *
     * @param[in] func A user-defined callback that receives audio playback state updates.
     * @param[in] data User data passed to @p func.
     *
     * @retval Result::InsufficientCondition The animation has not been loaded.
     *
     * @note To disable audio notifications, pass @c nullptr as @p func.
     *
     * @see LottieAudioResolver
     *
     * @note Experimental API
     */
    Result resolver(std::function<void(const LottieAudioResolver& info, void* data)> func, void* data) noexcept;

    /**
     * @brief Sets the master playback volume of the Lottie animation.
     *
     * The specified volume is applied to all media assets in the animation.
     * Each media asset preserves its own volume, and the effective playback
     * volume is calculated by multiplying the master volume by the media
     * asset's volume.
     *
     * A value of 1.0 preserves the original volume.
     * A value of 0.0 mutes all media.
     * Values greater than 1.0 amplify the playback volume.
     *
     * The recommended range is [0.0, 2.0].
     *
     * @param[in] value Master playback volume.
     *
     * @retval Result::InsufficientCondition If the animation is not loaded.
     *
     * @see LottieAnimation::volume()
     *
     * @note Experimental API
     */
    Result volume(float value) noexcept;

    /**
     * @brief Retrieves the master playback volume of the Lottie animation.
     *
     * @return The current master playback volume, otherwise 0 if the animation is not loaded.
     *
     * @see LottieAnimation::volume(float)
     *
     * @note Experimental API
     */
    float volume() const noexcept;

    /**
     * @brief Checks whether Lottie expressions are supported.
     *
     * @return @c true if expression support is enabled in this build, otherwise @c false.
     *
     * @since 1.2
     */
    static bool expressions() noexcept;

    /**
     * @brief Enables or disables the static color fallback for missing color controllers.
     *
     * When enabled, a static (non-keyframed) color property whose whole expression is a
     * direct fetch from a color control in a non-existent composition keeps its local
     * static RGB value instead of failing with a missing-member diagnostic.
     *
     * @param[in] enable Pass @c true to opt in to the fallback.
     *
     * @retval Result::InsufficientCondition If the animation is not loaded.
     *
     * @note Experimental API
     */
    Result staticColorFallback(bool enable) noexcept;

    /**
     * @brief Checks whether the static color fallback was actually used.
     *
     * @return @c true if a static color fallback was used during evaluation, otherwise @c false.
     *
     * @note Experimental API
     */
    bool staticColorUsed() const noexcept;

    /**
     * @brief Creates a new LottieAnimation object.
     *
     * @return A new LottieAnimation object.
     *
     * @since 0.15
     */
    static LottieAnimation* gen() noexcept;

private:
    ImagePolicy policyValue{};

    _TVG_PROTECTED_CTOR(LottieAnimation);
};

} //namespace

#endif //_THORVG_LOTTIE_H_
