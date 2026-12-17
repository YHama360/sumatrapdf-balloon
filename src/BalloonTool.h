/* Copyright 2026 the SumatraPDF project authors (see AUTHORS file).
   License: GPLv3 */

// The balloon tool: circles (hit areas) placed over the balloons of a drawing,
// each with a number; a table maps numbers to text. In hover mode the text of
// the circle under the mouse is shown next to the cursor.

struct MainWindow;
struct Gfx;

// shows / hides the tool's window; the mode keeps working while it is hidden
void ToggleBalloonPanel(MainWindow*);
// hover mode on / off (the toolbar button), with or without the window
void ToggleBalloonHover(MainWindow*);
// edit mode on / off (the toolbar button with the E)
void ToggleBalloonEdit(MainWindow*);
bool BalloonEditIsOn(MainWindow*);
bool BalloonPanelIsVisible(MainWindow*);
bool BalloonHoverIsOn(MainWindow*);
// the document of the window is about to change (tab switch, reload)
void BalloonOnDocChanging(MainWindow*);
// folds the "準備" (preparation) list out under its toolbar button, or away
void ToggleBalloonPrep(MainWindow*);
bool BalloonPrepIsOpen(MainWindow*);
// deletes the tool; only when the main window goes away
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
