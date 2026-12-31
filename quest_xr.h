#pragma once
#include <string>
#include <vector>
// quest_xr.cpp: the headset (OpenXR) side of the app.
struct QuestPad {
    float moveX, moveY, aimX, aimY, l, r;  // -1..1, triggers 0..1
    bool a, b, x, y, z, start;
};
bool questXrStart();               // before the game's main
bool questXrOn();
// The start screen (quest_setup.cpp fills it before the game runs): a page of rows and lines of text, and what the player did.
struct QuestStartRow {
    std::string name, value, help;
    bool usable = true;
    int opens = 0;  // 1: the haptics page, which quest_xr.cpp has
};
struct QuestStartPage {
    std::string title;
    std::vector<QuestStartRow> rows;
    std::vector<std::string> notes;
    std::string foot = "Stick: choose and change     A: press";
};
struct QuestStartEvent {
    int row = 0, by = 0;  // left -1, right 1
    bool pressed = false, back = false;
};
void questStart(const QuestStartPage& page, int row);
bool questStartNext(QuestStartEvent& e);  // false: nothing yet
void questStartOver();                    // "Starting" until the game's first picture
int questHidden();     // the cheats' Hidden Mansion: 0 as the game has it, 1 the USA one, 2 the European one
void questHouseMirror(bool on);  // game thread: in first person the game's world is turned round, left for right
void questMirrored();  // game thread: this frame's picture is turned round, left for right
bool questLefty();                        // the vacuum is in the left hand
void questAskStart();                     // quest_setup.cpp: the next start shows the screen
bool questXrPad(QuestPad& out);    // false until the headset session has run
void questRumble(bool on);
float questCullMargin();           // how much wider than the camera's view the game keeps things (1: not)
// The game's main view as it is drawn (game thread, once per game frame).
struct QuestScene {
    float view[3][4];         // world to camera
    float feet[3];            // where Luigi stands
    float face[2];            // the way he faces: x, z
    int room;
    float boy[4];             // the head-up display's Game Boy Horror in the picture; boy[1] <= boy[0]: none
    bool play;                // the player plays
    bool mirror;              // (quest_xr.cpp) the world is turned round in this frame
    float own[8];             // the player's hands in this frame: [0] 1 if they are there, turn, eyes, anchor (quest_xr.cpp)
};
void questScene(const QuestScene& scene);
void questCamera(float distance);  // game units from the camera to what it looks at
// First person (left grip and A): the frames of play drawn from Luigi's eyes; cutscenes and menus stay on the screen.
bool questFirstMode();                 // chosen
bool questMirrorNow();                 // ... and mirrored
bool questFirstNow();                  // this frame is drawn so
void questWalk(float& x, float& y);    // game thread: the stick relative to the player's view -> to the game's camera
int questFace(float& x, float& z);     // game thread: where Luigi should face: 0 as he does, 1 turn him, 2 only look so (he walks)
bool questTilt(float& up);             // game thread: the hand's tilt, radians; not while the arm itself follows the hand
// Game thread: a hand in the game's world (Luigi's feet are at `feet` now), where it points and its up side.
bool questHand(int left, const float feet[3], float at[3], float forward[3], float up[3]);
bool questEyes(const float feet[3], float at[3]);  // game thread: the player's head in the game's world
float questBeam();                     // how strong the flashlight's beam in the air is: 0 off
bool questHeartsHeld();                // the hearts are beside the Game Boy in the hand
int questSharp();                      // how sharp the picture is: 0 as the graphics chip can, 1 the most to 4 the least
bool questSucking();                   // the vacuum's trigger is held
struct QuestCheats {
    bool safe;             // nothing hurts Luigi
    float vacuum, ghosts;  // how strong the vacuum is, how much the ghosts take
};
QuestCheats questCheats();
bool questGoTo(int& map, int& point);  // game thread: once, when the player has chosen a place to go to
void questArm(bool follows);           // Luigi's arm is moved to it
bool questPulling();                   // the vacuum or a spray is on
void questBoyBox(const float box[4]);  // where the head-up display's Game Boy Horror is drawn, NDC
void questBoy();                       // the Game Boy Horror is up (its map or its view) in this frame
void questCallBox(const float box[4]);     // game thread: the professor's picture is drawn there in this frame, NDC
void questTextWindow(const float box[4]);  // game thread: a window with text is drawn there in this frame, NDC
void questHolds();       // game thread: the vacuum holds a ghost in this frame
// game thread: Luigi was hurt, by something at `from` (null: not known); his feet and the way he faces (x, z). Gives the angle it
// came from: 0 ahead of the player, 90 his right.
enum QuestHitKind : int { kHitAll, kHitPunch, kHitBig, kHitBite, kHitFire, kHitIce, kHitWater, kHitShock, kHitGrab, kHitKinds };
int questHit(int kind, const float* from, const float feet[3], const float front[2]);
const char* questHitName(int kind);
bool questHandsBlink();  // his hands show it as the game does
bool questCalling();   // the professor is on the Game Boy in the hand
bool questStands();    // the game does not move Luigi (a call, a talk): his hands would hang in the air
void questAlive();                     // game thread: Luigi's update runs (the game is not paused)
bool questNearWall();                  // the wall towards the game's camera is drawn too
