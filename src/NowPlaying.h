/**
 * @file    NowPlaying.h
 * @brief   In-memory model of the track currently playing in the app, plus the
 *          local clock interpolation that lets the progress bar advance with
 *          zero network traffic.
 *
 * The app pushes a snapshot only when something *changes* (track switch,
 * play/pause, seek). Between pushes the ESP estimates the live position by
 * adding the elapsed wall-clock time to the last reported position. This is the
 * single most important optimization in the firmware: a smooth, ticking
 * progress bar that costs no bandwidth and no CPU on the phone.
 */
#ifndef NOWPLAYING_H
#define NOWPLAYING_H

#include <Arduino.h>

/**
 * @class NowPlaying
 * @brief Snapshot of the playing track with monotonic-clock interpolation.
 */
class NowPlaying {
public:
    String   id;            ///< Stable track id (e.g. YouTube videoId)
    String   title;         ///< Track title
    String   artist;        ///< Artist / creator
    String   album;         ///< Album name (may be empty)
    String   thumbnailUrl;  ///< Album-art URL; rendered browser-side, never fetched here
    long     durationMs = 0;///< Total track length in milliseconds
    bool     playing    = false;  ///< True while audio is advancing
    bool     valid      = false;  ///< True once at least one snapshot was received

    // Extended state mirrored to the portal/app protocol (v1.0.0 device build).
    bool     favorite      = false; ///< Track is favorited in the app
    uint8_t  volume        = 100;   ///< App/player volume 0..100
    bool     shuffle       = false; ///< Shuffle mode
    uint8_t  repeatMode    = 0;     ///< 0 off, 1 one, 2 all
    String   nextTitle;             ///< Upcoming track title (optional)
    long     sleepRemainingS = 0;   ///< Sleep timer seconds remaining (0 = off)
    uint32_t sleepAtMs       = 0;   ///< millis() when sleepRemainingS was reported
    String   lyricLine;             ///< Current lyric line pushed by the app ("" = none)

    // --- Audio-reactive visualizer bands (pushed by the app's FFT) ---
    static constexpr uint8_t NUM_BANDS = 20;  ///< Must match the app's BANDS
    uint8_t  bands[NUM_BANDS] = {};           ///< Per-column level 0..100
    uint32_t bandsAtMs        = 0;            ///< millis() of the last viz frame

    /**
     * @brief True if a visualizer frame arrived recently enough to drive the bars.
     * @return true within 400 ms of the last `viz` push.
     */
    bool bandsFresh() const {
        return bandsAtMs != 0 && (millis() - bandsAtMs) < 400;
    }

    /** @brief Live sleep-timer seconds remaining, interpolated locally. */
    long currentSleepRemainingS() const {
        if (sleepRemainingS <= 0) return 0;
        const long elapsed = static_cast<long>((millis() - sleepAtMs) / 1000UL);
        const long left = sleepRemainingS - elapsed;
        return left > 0 ? left : 0;
    }

private:
    long     reportedPositionMs_ = 0;  ///< Position the app last reported
    uint32_t reportedAtMs_       = 0;  ///< millis() captured when it was reported

public:
    /**
     * @brief Replace the position/play-state and stamp it against the local clock.
     * @param positionMs Position reported by the app, in milliseconds.
     * @param isPlaying  Whether playback is currently advancing.
     *
     * Call this from the snapshot parser. The timestamp baseline is what makes
     * @ref currentPositionMs() able to interpolate forward.
     */
    void stampPosition(long positionMs, bool isPlaying) {
        reportedPositionMs_ = positionMs;
        reportedAtMs_       = millis();
        playing             = isPlaying;
    }

    /**
     * @brief Live, interpolated playback position in milliseconds.
     * @return Estimated position now: the reported position plus elapsed time
     *         when playing (clamped to @ref durationMs), or the frozen reported
     *         position when paused.
     */
    long currentPositionMs() const {
        if (!playing) return reportedPositionMs_;
        const long elapsed = static_cast<long>(millis() - reportedAtMs_);
        long pos = reportedPositionMs_ + elapsed;
        if (durationMs > 0 && pos > durationMs) pos = durationMs;
        return pos < 0 ? 0 : pos;
    }

    /**
     * @brief Fractional progress through the track, in [0.0, 1.0].
     * @return 0.0 when duration is unknown, else currentPosition / duration.
     */
    float progress() const {
        if (durationMs <= 0) return 0.0f;
        const float p = static_cast<float>(currentPositionMs()) / static_cast<float>(durationMs);
        return p < 0.f ? 0.f : (p > 1.f ? 1.f : p);
    }
};

#endif  // NOWPLAYING_H
