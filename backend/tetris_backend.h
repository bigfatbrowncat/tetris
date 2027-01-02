// ============================================================================
//  TetrisBackend — game logic API (the frontend/backend interface).
//  ---------------------------------------------------------------------------
//  Pure game state and rules: board, pieces, scoring, gravity, high score,
//  and the game's own key repeater (the system's key auto-repeat is not
//  used: the UI layer reports key down/up, and the game decides when a
//  held key repeats).
//  No rendering, no windowing, no OS-specific code. The frontend drives it:
//  keyDown/keyUp + update(dt) each frame, and reads state() to render.
// ============================================================================
#pragma once

#include <cstddef>

namespace tetris {

class TetrisBackend {
public:
    static constexpr int kCols = 10;  // board width  (cells)
    static constexpr int kRows = 20;  // board height (cells)
    static constexpr int kNumPieces = 7;

    // Logical input events (the UI layer maps raw keys to these).
    enum class Key : int {
        None = 0,
        Left, Right, Down,
        RotateCW, RotateCCW, HardDrop,
        Pause, Restart, Quit,
    };

    // A board cell: x grows right, y grows down from the top row.
    // color = piece id 0..6.
    struct Cell {
        int x, y;
        int color;
    };

    // Immutable per-frame view of the game state.
    struct Snapshot {
        int grid[kRows][kCols];  // -1 empty, else piece id
        Cell piece[4];           // active piece (board coordinates)
        Cell ghost[4];           // landing position (board coordinates)
        Cell next[4];            // next piece, rotation 0 (local 4x4 coordinates)
        int  pieceColor = -1;    // 0..6, or -1 when the game is over
        int  nextColor = 0;
        long score = 0, highScore = 0;
        int  level = 0, lines = 0;
        bool paused = false, gameOver = false;
    };

    // Loads "tetris_high.txt" (if present) and starts a fresh game.
    TetrisBackend();
    ~TetrisBackend();
    TetrisBackend(const TetrisBackend&) = delete;
    TetrisBackend& operator=(const TetrisBackend&) = delete;

    // Key state changes from the UI layer.
    //
    // Repeatable keys (Left, Right, Down, RotateCW): a press moves the
    // piece once immediately; then, unless the key is released, it repeats
    // every repeatIntervalMs(key, level) after a pause of one interval.
    // When several repeatable keys are held at once, the most recently
    // pressed one moves the piece; releasing it hands the movement back to
    // the previously pressed one.
    //
    // The other keys (RotateCCW, HardDrop, Pause, Restart, Quit) act once,
    // on the press.
    void keyDown(Key k);
    void keyUp(Key k);

    // The movement repeat interval (DT), in ms, for a given level: 110 ms
    // at level 0, 51.2/1.05 ≈ 48.76 ms at level 10 and above, linearly
    // interpolated in between.
    static double dtIntervalMs(int level);

    // The repeat interval (in ms) of a specific repeatable key: movement
    // (Left, Right, Down) repeats every dtIntervalMs(level); RotateCW at
    // 75% of the movement frequency, i.e. every DT/0.75 (slower).
    static double repeatIntervalMs(Key k, int level);

    // The gravity interval (ms per row) at a given level — the per-row fall
    // time. A pure query (the model's gravity itself is unchanged): the
    // frontend derives the visual slide timing of the falling piece from it
    // (the slide lasts a quarter of the per-row time).
    static int gravityIntervalMs(int level);

    // Advance the game by dt seconds (drives piece gravity).
    void update(double dtSeconds);

    // Current state (copied — safe to keep between frames).
    Snapshot state() const;

    bool quitRequested() const;

    // Persist the high score to "tetris_high.txt".
    void saveHighScore() const;

private:
    class Impl;
    Impl* m_impl;
};

}  // namespace tetris
