/* Copyright 2026 the SumatraPDF project authors (see AUTHORS file).
   License: GPLv3 */

// The balloon tool: circles (hit areas) placed over the balloons of a drawing,
// each with a number; a table maps numbers to text. In hover mode the text of
// the circle under the mouse is shown next to the cursor.

struct MainWindow;
struct Gfx;

void ToggleBalloonPanel(MainWindow*);
void CloseBalloonPanel(MainWindow*);
// true if Esc was used up by the tool
bool BalloonOnEsc(MainWindow*);

// canvas hooks; true if the event was used up by the tool
bool BalloonOnMouseMove(MainWindow*, Point, WPARAM key);
bool BalloonOnLeftDown(MainWindow*, Point, WPARAM key);
bool BalloonOnLeftUp(MainWindow*, Point);
bool BalloonOnDblClk(MainWindow*, Point, WPARAM key);
bool BalloonOnSetCursor(MainWindow*);
void PaintBalloons(MainWindow*, Gfx*);
