#include <Arduino.h>
#include <Seeed_GFX.h>
#include <string.h>
#include <Preferences.h>
#include "esp_sleep.h"
#include "driver/gpio.h"
#include "bb_captouch.h"

// ============================================================================
// HARDWARE CONFIGURATION (Seeed Studio reTerminal Sticky)
// ============================================================================
Seeed_GFX display(Seeed_Product::reTerminal_Sticky);

#define BTN_SELECT  4   // POWER / OK / AI button
#define BTN_UP      5   // UP button
#define BTN_DOWN    6   // DOWN button
#define BTN_LONG_MS 1500      // hold SELECT this long to sleep
#define TOUCH_ENABLED 1
#define BUZZER_PIN  48  // Passive PWM buzzer

// ============================================================================
// GAME ENUMS & DATA STRUCTURES
// ============================================================================
enum GameState {
  STATE_TITLE,
  STATE_PRIVACY_ROLE,
  STATE_SHOW_ROLE,
  STATE_EVENT_BANNER,
  STATE_DRAFT_CARD,
  STATE_SELECT_TARGET,
  STATE_PRIVACY_TASK,
  STATE_TASK_INPUT,
  STATE_FUGITIVE_TRAP,
  STATE_BLOOD_REVEAL,
  STATE_TURN_RESULT,
  STATE_GAME_OVER
};

enum CardType {
  CARD_REPAIR_RADIO,
  CARD_SCAVENGE_FUEL,
  CARD_BLOOD_TEST,
  CARD_SHED_LOCKDOWN,
  CARD_SHED_KEY,
  CARD_FLAMETHROWER,
  CARD_TRAP_CONTAM_RATION,
  CARD_TRAP_RIGGED_WIRE
};

enum MemberStatus {
  STATUS_OK = 0,
  STATUS_TESTED_CLEAN = 1,
  STATUS_LOCKED = 2,
  STATUS_FUGITIVE = 3,
  STATUS_DEAD = 4
};

enum AgendaType {
  AGENDA_HOARDER,       // Human: Survive with Fuel >= 4
  AGENDA_WHISTLEBLOWER, // Human: >= 1 suspect Locked in Shed at rescue
  AGENDA_MARTYR,        // Human: Paranoia <= 2 OR get wrongly locked & team wins
  AGENDA_PURIST,        // Infected: Escape without ever sabotaging
  AGENDA_SABOTEUR       // Infected: Trigger >= 2 sabotages/traps & outlive rival
};

enum IconType {
  ICON_RADIO,
  ICON_FUEL,
  ICON_DECK,
  ICON_PARANOIA
};

struct CrewMember {
  String name;
  bool isInfected;
  bool everSabotaged;
  int sabotageCount;
  MemberStatus status;
  AgendaType agenda;
  String clue;
  String act;          // what this crewmember did last turn
};

struct ActionCard {
  CardType type;
  bool blizzardMalfunction;
};

enum EndType {
  END_FULL_VICTORY,
  END_HOLLOW_SURVIVAL,
  END_ASSIMILATION_LOSS,
  END_FREEZE_LOSS,
  END_PARANOIA_COLLAPSE,
  END_LONE_SURVIVOR
};

// ============================================================================
// GLOBAL GAME STATE
// ============================================================================
GameState currentState = STATE_TITLE;
bool isSoloMode = true;
AgendaType commanderAgenda = AGENDA_HOARDER;   // solo: the player's own personal agenda
int lastAssignedIdx = -1;               // solo: crewmate the commander assigned this turn
bool aiRoundDone = false;               // solo: AI crew have acted this turn
bool cmdInfected = false;              // solo: the player (commander) is secretly Infected
bool restartArmed = false;                    // first tap arms restart, second confirms
unsigned long restartArmedAt = 0;
int playerCount = 3;          // 3 AI in Solo; 2..4 Humans in Pass-and-Play
int initialInfectedCount = 0;

int dayCount = 1;
int radioProgress = 0;        // Goal: 5
int fuelCount = 6;            // Lose at 0
int paranoiaLevel = 0;        // 0..5

CrewMember roster[4];
ActionCard deck[24];
int deckSize = 0;

ActionCard hand[2];
int cursorIdx = 0;            // Reusable menu/card/target cursor
int chosenCardIdx = 0;
int chosenTargetIdx = 0;
int activeCommanderIdx = 0;   // Tracks rotating commander in MP
int revealCursorIdx = 0;      // Used during role deal & task privacy checks
GameState privacyNext = STATE_TITLE;   // screen to show after the curtain
int privacyPlayerIdx = 0;              // player the curtain is for

String bannerTitle = "";
String bannerBody1 = "";
String bannerBody2 = "";
bool invertShockScreen = false;
EndType endReason = END_FULL_VICTORY;

unsigned long lastBtnTime = 0;
const unsigned long DEBOUNCE_MS = 180;

// ============================================================================
// AUDIO HELPERS (GPIO 48 Passive Buzzer)
// ============================================================================
void playClick() {
  tone(BUZZER_PIN, 1200, 18);
}

void playConfirm() {
  tone(BUZZER_PIN, 1600, 35);
}

void playHeartbeat(int paranoia) {
  int gap = max(60, 180 - paranoia * 22);
  tone(BUZZER_PIN, 140, 45);
  delay(gap);
  tone(BUZZER_PIN, 110, 60);
}

void playShockAlarm() {
  for (int i = 0; i < 4; i++) {
    tone(BUZZER_PIN, 2400, 90);
    delay(110);
    tone(BUZZER_PIN, 900, 90);
    delay(110);
  }
}

// ============================================================================
// MODULAR ART HOOKS (Swap in 1-bit C-arrays here after MVP playtesting)
// ============================================================================
void drawPortrait(int slotIndex, int x, int y, int w, int h, MemberStatus st) {
  display.drawRect(x, y, w, h, TFT_BLACK);

  // Simple geometric placeholder silhouette
  int cx = x + w / 2;
  int cy = y + h / 2 - 4;
  display.drawCircle(cx, cy - 4, 12, TFT_BLACK);         // Hood/Head
  display.drawRect(cx - 8, cy - 8, 16, 6, TFT_BLACK);    // Goggles
  display.drawRect(cx - 16, cy + 10, 32, 16, TFT_BLACK); // Parka shoulders

  if (st == STATUS_LOCKED) {
    // Draw shed prison bars over placeholder
    for (int bx = x + 6; bx < x + w - 4; bx += 10) {
      display.fillRect(bx, y + 2, 3, h - 4, TFT_BLACK);
    }
  } else if (st == STATUS_FUGITIVE) {
    display.fillRect(x + 2, y + 2, w - 4, h - 4, TFT_BLACK);
    display.setTextColor(TFT_WHITE, TFT_BLACK);
    display.setTextDatum(MC_DATUM);
    display.drawString("FUGITIVE", cx, y + h / 2, 2);
  } else if (st == STATUS_DEAD) {
    display.drawLine(x + 4, y + 4, x + w - 4, y + h - 4, TFT_BLACK);
    display.drawLine(x + w - 4, y + 4, x + 4, y + h - 4, TFT_BLACK);
  }
}

void drawHudIcon(IconType type, int x, int y, uint16_t color) {
  switch (type) {
    case ICON_RADIO:
      display.drawTriangle(x + 8, y + 2, x + 2, y + 16, x + 14, y + 16, color);
      display.drawCircle(x + 8, y + 3, 4, color);
      break;
    case ICON_FUEL:
      display.drawRect(x + 3, y + 3, 10, 13, color);
      display.drawLine(x + 3, y + 3, x + 13, y + 16, color);
      break;
    case ICON_DECK:
      display.drawRect(x + 2, y + 4, 10, 12, color);
      display.drawRect(x + 5, y + 2, 10, 12, color);
      break;
    case ICON_PARANOIA:
      display.drawTriangle(x + 8, y + 2, x + 1, y + 16, x + 15, y + 16, color);
      display.fillRect(x + 7, y + 6, 2, 5, color);
      display.fillRect(x + 7, y + 13, 2, 2, color);
      break;
  }
}

// ============================================================================
// GAME LOGIC HELPERS
// ============================================================================
String getCardTitle(CardType t) {
  switch (t) {
    case CARD_REPAIR_RADIO:
    case CARD_TRAP_RIGGED_WIRE:
      return "REPAIR RADIO";
    case CARD_SCAVENGE_FUEL:
    case CARD_TRAP_CONTAM_RATION:
      return "SCAVENGE FUEL";
    case CARD_BLOOD_TEST:
      return "BLOOD TEST";
    case CARD_SHED_LOCKDOWN:
      return "SHED LOCKDOWN";
    case CARD_SHED_KEY:
      return "SHED KEY";
    case CARD_FLAMETHROWER:
      return "FLAMETHROWER";
  }
  return "UNKNOWN";
}

String getCardSubtitle(CardType t) {
  switch (t) {
    case CARD_REPAIR_RADIO:
    case CARD_TRAP_RIGGED_WIRE:
      return "+1 RADIO // ASSIGN CREW";
    case CARD_SCAVENGE_FUEL:
    case CARD_TRAP_CONTAM_RATION:
      return "+2 FUEL // ASSIGN CREW";
    case CARD_BLOOD_TEST:
      return "-2 FUEL // TEST SUSPECT";
    case CARD_SHED_LOCKDOWN:
      return "CONTAIN 1 SUSPECT";
    case CARD_SHED_KEY:
      return "RELEASE LOCKED (-1 PARA)";
    case CARD_FLAMETHROWER:
      return "ELIMINATE TARGET / HUNT";
  }
  return "";
}

String getAgendaName(AgendaType a) {
  switch (a) {
    case AGENDA_HOARDER:       return "HOARDER: End with Fuel >= 4";
    case AGENDA_WHISTLEBLOWER: return "WHISTLEBLOWER: >=1 Locked at win";
    case AGENDA_MARTYR:        return "MARTYR: Para <=2 OR locked & win";
    case AGENDA_PURIST:        return "PURIST: Escape w/o sabotaging";
    case AGENDA_SABOTEUR:      return "SABOTEUR: >=2 sabotages & lone host";
  }
  return "";
}

String getParanoiaLabel() {
  if (paranoiaLevel <= 1) return "LOW";
  if (paranoiaLevel <= 3) return "MED";
  return "HIGH";
}

void assignClue(int targetIdx, bool forceTrue) {
  const char* realClues[] = {
    "KEYS MISSING", "BLOOD STAIN", "NO ALIBI", "WIRE BURNED", "SHED SCRATCH"
  };
  const char* fakeClues[] = {
    "SHADOW SEEN", "PULSE SPIKE", "WHISPERING", "GLANCE BACK", "COLD BREATH"
  };

  if (forceTrue || paranoiaLevel < 3) {
    roster[targetIdx].clue = realClues[random(0, 5)];
  } else {
    // At High Paranoia (3..5), inject hallucinated clues
    roster[targetIdx].clue = fakeClues[random(0, 5)];
  }
}

void buildDeck() {
  deckSize = 0;
  // 18-card base deck composition
  CardType baseCards[18] = {
    CARD_REPAIR_RADIO, CARD_REPAIR_RADIO, CARD_REPAIR_RADIO, CARD_REPAIR_RADIO, CARD_REPAIR_RADIO,
    CARD_SCAVENGE_FUEL, CARD_SCAVENGE_FUEL, CARD_SCAVENGE_FUEL, CARD_SCAVENGE_FUEL,
    CARD_BLOOD_TEST, CARD_BLOOD_TEST, CARD_BLOOD_TEST,
    CARD_SHED_LOCKDOWN, CARD_SHED_LOCKDOWN,
    CARD_SHED_KEY, CARD_SHED_KEY,
    CARD_FLAMETHROWER, CARD_FLAMETHROWER
  };

  // Pick 3 task indices to hide Blizzard Malfunctions
  int m1 = random(0, 9);
  int m2 = (m1 + 3) % 9;
  int m3 = (m1 + 6) % 9;

  for (int i = 0; i < 18; i++) {
    deck[deckSize].type = baseCards[i];
    deck[deckSize].blizzardMalfunction = (i == m1 || i == m2 || i == m3);
    deckSize++;
  }

  // Fisher-Yates shuffle
  for (int i = deckSize - 1; i > 0; i--) {
    int j = random(0, i + 1);
    ActionCard tmp = deck[i];
    deck[i] = deck[j];
    deck[j] = tmp;
  }
}

ActionCard drawOneCard() {
  if (deckSize <= 0) {
    buildDeck();
  }
  deckSize--;
  return deck[deckSize];
}

void insertTrapNearTop(CardType trapType) {
  if (deckSize >= 23) return;
  int depth = min(deckSize, (int)random(0, 4));
  int insertPos = deckSize - depth;
  for (int i = deckSize; i > insertPos; i--) {
    deck[i] = deck[i - 1];
  }
  deck[insertPos].type = trapType;
  deck[insertPos].blizzardMalfunction = false;
  deckSize++;
}

int countActiveCrew(bool onlyHumans) {
  int cnt = 0;
  for (int i = 0; i < playerCount; i++) {
    if (roster[i].status == STATUS_OK || roster[i].status == STATUS_TESTED_CLEAN) {
      if (!onlyHumans || !roster[i].isInfected) cnt++;
    }
  }
  return cnt;
}

int countLivingInfected() { return countLivingInfectedAI() + ((isSoloMode && cmdInfected) ? 1 : 0); }
int countLivingInfectedAI() {
  int cnt = 0;
  for (int i = 0; i < playerCount; i++) {
    if (roster[i].isInfected && roster[i].status != STATUS_DEAD) cnt++;
  }
  return cnt;
}

int countUncontainedInfected() { return countUncontainedInfectedAI() + ((isSoloMode && cmdInfected) ? 1 : 0); }
int countUncontainedInfectedAI() {
  int cnt = 0;
  for (int i = 0; i < playerCount; i++) {
    if (roster[i].isInfected &&
(roster[i].status == STATUS_OK ||
roster[i].status == STATUS_TESTED_CLEAN ||
roster[i].status == STATUS_FUGITIVE)) {
cnt++;
}
}
return cnt;
}
void initNewGame() {
dayCount = 1;
radioProgress = 0;
fuelCount = 6;
paranoiaLevel = 0;
invertShockScreen = false;
activeCommanderIdx = 0;
playerCount = isSoloMode ? 3 : playerCount;
const char* soloNames[3] = { "MECH. VANCE", "MEDIC BLAIR", "PILOT MAC" };
const char* mpNames[4]   = { "PLAYER 1", "PLAYER 2", "PLAYER 3", "PLAYER 4" };
for (int i = 0; i < playerCount; i++) {
roster[i].name = isSoloMode ? soloNames[i] : mpNames[i];
roster[i].isInfected = false;
roster[i].everSabotaged = false;
roster[i].sabotageCount = 0;
roster[i].status = STATUS_OK;
roster[i].clue = "NO INCIDENTS";
roster[i].act = "ON WATCH";
}
// Roll hidden scenario probability
int roll = random(0, 100);
if (isSoloMode) {
// 80% 1 Infected, 20% 0 Infected (False Alarm)
initialInfectedCount = (roll < 80) ? 1 : 0;
} else {
// 65% 1 Infected, 20% 2 Infected (Apex Host), 15% 0 Infected
if (roll < 15) initialInfectedCount = 0;
else if (roll < 80) initialInfectedCount = 1;
else initialInfectedCount = (playerCount >= 3) ? 2 : 1;
}
// Solo: the commander can be secretly Infected (10%), on top of the AI roll
cmdInfected = isSoloMode && (random(0, 100) < 10);
if (cmdInfected) initialInfectedCount++;
// Assign hidden infected roles
int assigned = 0;
while (assigned < initialInfectedCount) {
int idx = random(0, playerCount);
if (!roster[idx].isInfected) {
roster[idx].isInfected = true;
assigned++;
}
}
// Assign dual personal agendas
for (int i = 0; i < playerCount; i++) {
if (roster[i].isInfected) {
roster[i].agenda = (random(0, 2) == 0) ? AGENDA_PURIST : AGENDA_SABOTEUR;
} else {
int r = random(0, 3);
roster[i].agenda = (r == 0) ? AGENDA_HOARDER : (r == 1 ? AGENDA_WHISTLEBLOWER : AGENDA_MARTYR);
}
}
aiRoundDone = false;
lastAssignedIdx = -1;
commanderAgenda = (AgendaType)random(0, 3);   // HOARDER / WHISTLEBLOWER / MARTYR
buildDeck();
if (isSoloMode) {
revealCursorIdx = 0;
currentState = STATE_SHOW_ROLE;
} else {
revealCursorIdx = 0;
cursorIdx = 0;
currentState = STATE_PRIVACY_ROLE;
}
}
// Shows the privacy curtain for another player before revealing private info
void enterPrivacy(int playerIdx, GameState next) {
  privacyPlayerIdx = playerIdx;
  privacyNext = next;
  currentState = STATE_PRIVACY_TASK;
}

void drawTwoCardsForTurn() {
hand[0] = drawOneCard();
hand[1] = drawOneCard();
cursorIdx = 0;
if (isSoloMode) currentState = STATE_DRAFT_CARD;
else enterPrivacy(activeCommanderIdx, STATE_DRAFT_CARD);
}
void startTurn() {
// 1. Check end-of-game conditions before starting turn
if (fuelCount <= 0) {
endReason = END_FREEZE_LOSS;
currentState = STATE_GAME_OVER;
return;
}
if (radioProgress >= 5) {
if (countUncontainedInfected() > 0) {
endReason = END_ASSIMILATION_LOSS;
} else {
endReason = END_FULL_VICTORY;
}
currentState = STATE_GAME_OVER;
return;
}
// 1b. Multiplayer: game ends automatically when 1 or fewer players are still alive
if (!isSoloMode) {
  int alive = 0, lastIdx = -1;
  for (int i = 0; i < playerCount; i++) {
    if (roster[i].status != STATUS_DEAD) { alive++; lastIdx = i; }
  }
  if (alive <= 1) {
    if (alive == 1 && roster[lastIdx].isInfected && countUncontainedInfected() > 0) {
      endReason = END_ASSIMILATION_LOSS;   // lone Infected escapes
    } else {
      endReason = END_LONE_SURVIVOR;
    }
    currentState = STATE_GAME_OVER;
    return;
  }
}
// Check if all crew are locked or dead
int playableCrew = countActiveCrew(false);
if (playableCrew == 0) {
if (initialInfectedCount == 0 && countLivingInfected() == 0) {
endReason = END_PARANOIA_COLLAPSE;
invertShockScreen = true;
playShockAlarm();
} else {
endReason = END_FREEZE_LOSS;
}
currentState = STATE_GAME_OVER;
return;
}
// 2. Check Fugitive Turn (if any revealed Infected is roaming corridors)
for (int i = 0; i < playerCount; i++) {
if (roster[i].status == STATUS_FUGITIVE) {
if (isSoloMode) {
// AI Fugitive plants a hidden trap card near top of deck
CardType trap = (random(0, 2) == 0) ? CARD_TRAP_CONTAM_RATION : CARD_TRAP_RIGGED_WIRE;
insertTrapNearTop(trap);
bannerTitle = "CORRIDOR MOVEMENT DETECTED";
bannerBody1 = roster[i].name + " IS ROAMING OUTSIDE.";
bannerBody2 = "NEW TRAP MAY BE MIXED IN DECK.";
currentState = STATE_EVENT_BANNER;
return;
} else {
chosenTargetIdx = i;
cursorIdx = 0;
enterPrivacy(i, STATE_FUGITIVE_TRAP);
return;
}
}
}
// 3. In 1P Solo Mode: AI random chance to release a locked crewmate
if (isSoloMode) {
for (int i = 0; i < playerCount; i++) {
if (roster[i].status == STATUS_LOCKED) {
int releaseChance = (countUncontainedInfected() > 0) ? 30 : 15;
if (random(0, 100) < releaseChance) {
roster[i].status = STATUS_OK;
roster[i].clue = "ESCAPED SHED";
paranoiaLevel = min(5, paranoiaLevel + 1);
bannerTitle = "SHED DOOR UNLOCKED!";
bannerBody1 = roster[i].name + " WAS FREED OVERNIGHT.";
bannerBody2 = "SOMEONE SLIPPED THEM THE KEY.";
currentState = STATE_EVENT_BANNER;
return;
}
}
}
}
// 4. Random Assimilation / Shed Break-In Event (18% chance when someone is locked & infected is free)
if (countUncontainedInfected() > 0 && random(0, 100) < 18) {
for (int i = 0; i < playerCount; i++) {
if (roster[i].status == STATUS_LOCKED) {
roster[i].isInfected = true;
roster[i].status = STATUS_OK;
roster[i].clue = "SHED BREACHED";
playShockAlarm();
bannerTitle = "EVENT: SHED BREAK-IN!";
bannerBody1 = "WHITEOUT BREACH AT SHED CELL.";
bannerBody2 = roster[i].name + " FREED & ASSIMILATED!";
currentState = STATE_EVENT_BANNER;
return;
}
}
}
drawTwoCardsForTurn();
}
String crewSummary() {
  String out = "";
  for (int i = 0; i < playerCount; i++) {
    if (i > 0) out += "  |  ";
    out += roster[i].name + ": " + roster[i].act;
  }
  return out;
}

// High paranoia makes tasks fail: 3 -> 10%, 4 -> 20%, 5 -> 30%
bool paranoiaFails() {
  if (paranoiaLevel < 3) return false;
  int chance = (paranoiaLevel - 2) * 10;
  return random(0, 100) < chance;
}

// ---- Solo AI crew: each AI acts on its own turn toward its secret agenda ----
int aiSuspectIndex(int self) {
  int best = -1, bestScore = 0;
  for (int j = 0; j < playerCount; j++) {
    if (j == self || roster[j].status != STATUS_OK) continue;
    int score = roster[j].sabotageCount * 2 + (roster[j].clue != "NO INCIDENTS" ? 1 : 0);
    if (score > bestScore) { bestScore = score; best = j; }
  }
  return best;
}

// Infected AI decide to sabotage from their agenda; humans never do
bool sabotageIntent(int i) {
  if (!roster[i].isInfected) return false;
  if (roster[i].agenda == AGENDA_PURIST) return false;                 // escape without sabotage
  if (roster[i].agenda == AGENDA_SABOTEUR) return roster[i].sabotageCount < 2 || random(0, 100) < 50;
  return false;
}

void aiDoRepair(int i, bool sab) {
  CrewMember &m = roster[i];
  if (sab) {
    m.sabotageCount++; m.everSabotaged = true;
    radioProgress = max(0, radioProgress - 1);
    paranoiaLevel = min(5, paranoiaLevel + 1);
    assignClue(i, true);
    m.act = "SABOTAGED RADIO";
  } else if (random(0, 100) < 15 || paranoiaFails()) {                // blizzard malfunction or nerves
    paranoiaLevel = min(5, paranoiaLevel + 1);
    assignClue(i, false);
    m.act = "MALFUNCTION";
  } else {
    radioProgress = min(5, radioProgress + 1);
    m.act = "REPAIRED RADIO";
  }
}

void aiDoScavenge(int i, bool sab) {
  CrewMember &m = roster[i];
  if (sab) {
    m.sabotageCount++; m.everSabotaged = true;
    fuelCount = max(0, fuelCount - 1);
    paranoiaLevel = min(5, paranoiaLevel + 1);
    assignClue(i, true);
    m.act = "SABOTAGED FUEL";
  } else if (paranoiaFails()) {
    paranoiaLevel = min(5, paranoiaLevel + 1);
    assignClue(i, false);
    m.act = "FUMBLED FUEL";
  } else {
    fuelCount += 2;
    m.act = "SCAVENGED FUEL";
  }
}

void aiLock(int i, int t) {
  roster[t].status = STATUS_LOCKED;
  roster[t].clue = "SHED: LOCKED";
  paranoiaLevel = min(5, paranoiaLevel + 1);
  roster[i].act = "LOCKED " + roster[t].name;
}

void aiBlood(int i, int t) {
  fuelCount = max(0, fuelCount - 2);
  if (paranoiaLevel >= 3 && random(0, 100) < 15) {
    paranoiaLevel = min(5, paranoiaLevel + 1);
    roster[t].clue = "SAMPLE SKEW";
    roster[i].act = "TEST FAILED";
  } else if (roster[t].isInfected) {
    roster[t].status = STATUS_FUGITIVE;
    roster[t].clue = "CONTAMINATED";
    roster[i].act = "TESTED " + roster[t].name;
  } else {
    roster[t].status = STATUS_TESTED_CLEAN;
    roster[t].clue = "TEST: HUMAN";
    roster[i].act = "TESTED " + roster[t].name;
  }
}

void aiSoloTurn(int i) {
  CrewMember &m = roster[i];
  if (m.status != STATUS_OK && m.status != STATUS_TESTED_CLEAN) {
    m.act = (m.status == STATUS_LOCKED) ? String("IN SHED") : (m.status == STATUS_FUGITIVE ? String("ROAMING") : String("DOWN"));
    return;
  }
  switch (m.agenda) {
    case AGENDA_HOARDER:                                              // hoards fuel, avoids costly tests
      aiDoScavenge(i, false);
      break;
    case AGENDA_WHISTLEBLOWER: {                                      // accuses the most suspicious crewmate
      int t = aiSuspectIndex(i);
      if (t >= 0 && paranoiaLevel < 5) aiLock(i, t);
      else if (t >= 0 && fuelCount > 2) aiBlood(i, t);
      else aiDoRepair(i, false);
      break; }
    case AGENDA_MARTYR:                                               // keeps paranoia low
      if (paranoiaLevel > 2) aiDoScavenge(i, false); else aiDoRepair(i, false);
      break;
    case AGENDA_PURIST:                                               // honest assist, never sabotages
      aiDoRepair(i, false);
      break;
    case AGENDA_SABOTEUR:                                             // sabotages to build its count
      aiDoRepair(i, sabotageIntent(i));
      break;
  }
}

void soloCrewRound(int skip) {
  for (int i = 0; i < playerCount; i++) {
    if (i != skip) aiSoloTurn(i);
  }
}

void resolveTaskExecution(int targetIdx, bool playerChoseSabotage) {
ActionCard card = hand[chosenCardIdx];
lastAssignedIdx = targetIdx;
  bool doSabotage = false;
  if (isSoloMode) {
    if (cmdInfected) {
      doSabotage = playerChoseSabotage;                              // commander's own choice
    } else {
      doSabotage = sabotageIntent(targetIdx);
    }
  } else {
    doSabotage = playerChoseSabotage;
  }
  // Check if card was a Fugitive Trap Card
if (card.type == CARD_TRAP_CONTAM_RATION) {
roster[targetIdx].isInfected = true;
fuelCount += 2;
bannerTitle = "SCAVENGE COMPLETE (+2 FUEL)";
bannerBody1 = roster[targetIdx].name + " ATE FOUND RATIONS.";
bannerBody2 = "SOMETHING TASTED METALLIC...";
currentState = STATE_TURN_RESULT;
return;
}
if (card.type == CARD_TRAP_RIGGED_WIRE) {
fuelCount = max(0, fuelCount - 2);
paranoiaLevel = min(5, paranoiaLevel + 1);
assignClue(targetIdx, false);
playShockAlarm();
bannerTitle = "TRAP: RIGGED WIRING!";
bannerBody1 = "PANEL EXPLODED (-2 FUEL)!";
bannerBody2 = "PARANOIA RISES AT OUTPOST.";
currentState = STATE_TURN_RESULT;
return;
}
// Normal Repair or Scavenge resolution
if (doSabotage) {
roster[targetIdx].everSabotaged = true;
roster[targetIdx].sabotageCount++;
paranoiaLevel = min(5, paranoiaLevel + 1);
assignClue(targetIdx, true);
if (card.type == CARD_REPAIR_RADIO) {
radioProgress = max(0, radioProgress - 1);
bannerTitle = "MISSION SABOTAGED!";
bannerBody1 = "RADIO CIRCUITS FRIED (-1 RADIO).";
bannerBody2 = roster[targetIdx].name + " CLAIMS EQUIPMENT JAM.";
} else {
fuelCount = max(0, fuelCount - 1);
bannerTitle = "MISSION SABOTAGED!";
bannerBody1 = "FUEL LINE PUNCTURED (-1 FUEL).";
bannerBody2 = roster[targetIdx].name + " BLAMES THE BLIZZARD.";
}
} else if (!card.blizzardMalfunction && paranoiaFails()) {
    // Nerves: high paranoia makes the task fail with no hidden malfunction
    paranoiaLevel = min(5, paranoiaLevel + 1);
    assignClue(targetIdx, false);
    bannerTitle = "TASK FAILED: NERVES";
    bannerBody1 = card.type == CARD_REPAIR_RADIO ? "HANDS SHAKING, ANTENNA UNSTEADY (+0 RADIO)." : "HANDS SHAKING, NOTHING SALVAGED (+0 FUEL).";
    bannerBody2 = "CREW SUSPECTS " + roster[targetIdx].name + "!";
  } else if (card.blizzardMalfunction) {
// Natural malfunction mimics sabotage even when Human is innocent!
paranoiaLevel = min(5, paranoiaLevel + 1);
assignClue(targetIdx, false);
if (card.type == CARD_REPAIR_RADIO) {
bannerTitle = "BLIZZARD MALFUNCTION!";
bannerBody1 = "ICE FROZE ANTENNA (+0 RADIO).";
bannerBody2 = "CREW SUSPECTS " + roster[targetIdx].name + "!";
} else {
fuelCount = max(0, fuelCount - 1);
bannerTitle = "BLIZZARD MALFUNCTION!";
bannerBody1 = "DRUM LEAKED IN STORM (-1 FUEL).";
bannerBody2 = "CREW SUSPECTS " + roster[targetIdx].name + "!";
}
} else {
// Clean success
if (card.type == CARD_REPAIR_RADIO) {
radioProgress = min(5, radioProgress + 1);
bannerTitle = "RADIO REPAIRED (+1)";
bannerBody1 = "SIGNAL STRENGTH: " + String(radioProgress) + "/5.";
bannerBody2 = roster[targetIdx].name + " RETURNED SAFELY.";
} else {
fuelCount += 2;
// Mid-game silent assimilation risk if Infected scavenges alone
if (roster[targetIdx].isInfected && random(0, 100) < 25) {
for (int k = 0; k < playerCount; k++) {
if (k != targetIdx && !roster[k].isInfected && roster[k].status == STATUS_OK) {
roster[k].isInfected = true;
break;
}
}
}
bannerTitle = "FUEL SCAVENGED (+2)";
bannerBody1 = "GENERATOR FUEL: " + String(fuelCount) + ".";
bannerBody2 = roster[targetIdx].name + " SECURED RESERVES.";
}
}
if (isSoloMode) {
    roster[targetIdx].act = doSabotage ? String("SABOTAGED ") + (card.type == CARD_REPAIR_RADIO ? "RADIO" : "FUEL")
                          : (card.blizzardMalfunction ? String("MALFUNCTION")
                          : (card.type == CARD_REPAIR_RADIO ? String("REPAIRED RADIO") : String("SCAVENGED FUEL")));
    
  }
  currentState = STATE_TURN_RESULT;
}
void resolveTargetedCard(int targetIdx) {
  lastAssignedIdx = -1;
ActionCard card = hand[chosenCardIdx];
if (card.type == CARD_BLOOD_TEST) {
fuelCount = max(0, fuelCount - 2);
playHeartbeat(paranoiaLevel);
// 15% Sample Skew glitch at High Paranoia (3..5)
if (paranoiaLevel >= 3 && random(0, 100) < 15) {
paranoiaLevel = min(5, paranoiaLevel + 1);
roster[targetIdx].clue = "SAMPLE SKEW";
invertShockScreen = false;
bannerTitle = "BLOOD TEST: INCONCLUSIVE";
bannerBody1 = "WIRE COOLED TOO FAST (-2 FUEL).";
bannerBody2 = roster[targetIdx].name + " SAMPLE UNREADABLE!";
currentState = STATE_BLOOD_REVEAL;
return;
}
if (roster[targetIdx].isInfected) {
roster[targetIdx].status = STATUS_FUGITIVE;
roster[targetIdx].clue = "CONTAMINATED";
invertShockScreen = true;
playShockAlarm();
bannerTitle = "CONTAMINATED!!";
bannerBody1 = roster[targetIdx].name + " BLOOD LEAPED FROM DISH!";
bannerBody2 = "TARGET FLED AS [FUGITIVE]!";
} else {
roster[targetIdx].status = STATUS_TESTED_CLEAN;
roster[targetIdx].clue = "TEST: HUMAN";
invertShockScreen = false;
bannerTitle = "BLOOD TEST: HUMAN";
bannerBody1 = roster[targetIdx].name + " BLOOD REMAINED INERT.";
bannerBody2 = "2 GENERATOR FUEL CONSUMED.";
}
currentState = STATE_BLOOD_REVEAL;
} else if (card.type == CARD_SHED_LOCKDOWN) {
roster[targetIdx].status = STATUS_LOCKED;
roster[targetIdx].clue = "SHED: LOCKED";
paranoiaLevel = min(5, paranoiaLevel + 1);
bannerTitle = "SUSPECT LOCKED IN SHED";
bannerBody1 = roster[targetIdx].name + " CONTAINED BEHIND BARS.";
bannerBody2 = "PARANOIA RISES (+1).";
currentState = STATE_TURN_RESULT;
} else if (card.type == CARD_SHED_KEY) {
roster[targetIdx].status = STATUS_OK;
roster[targetIdx].clue = "RELEASED";
paranoiaLevel = max(0, paranoiaLevel - 1);
bannerTitle = "SHED UNLOCKED";
bannerBody1 = roster[targetIdx].name + " RETURNED TO DUTY.";
bannerBody2 = "TRUST RESTORED (-1 PARANOIA).";
currentState = STATE_TURN_RESULT;
} else if (card.type == CARD_FLAMETHROWER) {
roster[targetIdx].status = STATUS_DEAD;
roster[targetIdx].clue = "TORCHED";
paranoiaLevel = min(5, paranoiaLevel + 1);
playShockAlarm();
bannerTitle = "FLAMETHROWER DISCHARGED";
bannerBody1 = roster[targetIdx].name + " ELIMINATED.";
bannerBody2 = roster[targetIdx].isInfected ? "HOST BIOMASS DESTROYED!" : "NO MUTATION DETECTED...";
currentState = STATE_TURN_RESULT;
}
}
// ============================================================================
// RENDERING (800x480 1-Bit Wireframe UI)
// ============================================================================
void renderScreen() {
uint16_t bg = invertShockScreen ? TFT_BLACK : TFT_WHITE;
uint16_t fg = invertShockScreen ? TFT_WHITE : TFT_BLACK;
display.fillScreen(bg);
display.setTextColor(fg, bg);
if (currentState == STATE_TITLE) {
display.fillRect(0, 0, 800, 64, TFT_BLACK);
display.setTextColor(TFT_WHITE, TFT_BLACK);
display.setTextDatum(MC_DATUM);
display.drawString("BLOOD TEST // OUTPOST 31", 400, 32, 4);
display.setTextColor(TFT_BLACK, TFT_WHITE);
display.drawString("1-BIT PSYCHOLOGICAL SURVIVAL DEDUCTION", 400, 105, 2);
display.drawString("UP/DOWN: SELECT MODE   |   SELECT: START", 400, 135, 2);
const char* modes[4] = {
"1P SOLO (COMMANDER + 3 AI CREW)",
"2P PASS-AND-PLAY",
"3P PASS-AND-PLAY",
"4P PASS-AND-PLAY"
};
for (int i = 0; i < 4; i++) {
int by = 180 + i * 62;
if (cursorIdx == i) {
display.fillRect(160, by, 480, 48, TFT_BLACK);
display.setTextColor(TFT_WHITE, TFT_BLACK);
} else {
display.drawRect(160, by, 480, 48, TFT_BLACK);
display.setTextColor(TFT_BLACK, TFT_WHITE);
}
display.drawString(modes[i], 400, by + 24, 2);
}
display.update();
return;
}
if (currentState == STATE_PRIVACY_ROLE || currentState == STATE_PRIVACY_TASK) {
int pIdx = (currentState == STATE_PRIVACY_ROLE) ? revealCursorIdx : privacyPlayerIdx;
display.drawRect(40, 40, 720, 400, TFT_BLACK);
display.drawRect(46, 46, 708, 388, TFT_BLACK);
display.setTextDatum(MC_DATUM);
display.drawString("PRIVACY CURTAIN", 400, 130, 4);
display.drawString("PASS DEVICE TO: " + roster[pIdx].name, 400, 210, 4);
display.drawString("[PRESS SELECT WHEN ALONE]", 400, 310, 2);
display.update();
return;
}
if (currentState == STATE_SHOW_ROLE) {
    bool cmd = isSoloMode;
    int pIdx = revealCursorIdx;
    bool inf = cmd ? cmdInfected : roster[pIdx].isInfected;
    AgendaType ag = cmd ? commanderAgenda : roster[pIdx].agenda;
    String who = cmd ? String("STATION COMMANDER") : roster[pIdx].name;
    display.drawRect(40, 40, 720, 400, TFT_BLACK);
    display.setTextDatum(MC_DATUM);
    display.drawString(who + " — SECRET DOSSIER", 400, 95, 4);
    if (inf) {
      display.fillRect(180, 135, 440, 60, TFT_BLACK);
      display.setTextColor(TFT_WHITE, TFT_BLACK);
      display.drawString("ROLE: INFECTED (APEX HOST)", 400, 165, 4);
      display.setTextColor(TFT_BLACK, TFT_WHITE);
      display.drawString("WIN ALONE: Eliminate rival Infected & escape!", 400, 225, 2);
    } else {
      display.drawRect(180, 135, 440, 60, TFT_BLACK);
      display.drawString(cmd ? "ROLE: HUMAN (COMMANDER)" : "ROLE: HUMAN", 400, 165, 4);
      display.drawString("SHARED GOAL: Reach Radio 5/5 before Fuel 0", 400, 225, 2);
    }
    display.drawRect(100, 265, 600, 70, TFT_BLACK);
    display.drawString("PERSONAL AGENDA:", 400, 285, 2);
    display.drawString(getAgendaName(ag), 400, 315, 2);
    display.drawString(cmd ? "[PRESS SELECT TO START]" : "[PRESS SELECT TO HIDE & PASS]", 400, 390, 2);
    display.update();
    return;
  }
  if (currentState == STATE_TASK_INPUT) {
int pIdx = chosenTargetIdx;
display.drawRect(40, 40, 720, 400, TFT_BLACK);
display.setTextDatum(MC_DATUM);
display.drawString(roster[pIdx].name + " — MISSION INPUT", 400, 100, 4);
display.drawString("TASK: " + getCardTitle(hand[chosenCardIdx].type), 400, 155, 2);
if (!(isSoloMode ? cmdInfected : roster[pIdx].isInfected)) {
display.fillRect(200, 210, 400, 65, TFT_BLACK);
display.setTextColor(TFT_WHITE, TFT_BLACK);
display.drawString("ASSIST MISSION (HUMAN)", 400, 242, 4);
display.setTextColor(TFT_BLACK, TFT_WHITE);
display.drawString("[PRESS SELECT TO CONFIRM]", 400, 340, 2);
} else {
const char* choices[2] = { "ASSIST (BLEND IN)", "SABOTAGE (-1 RESOURCE)" };
for (int i = 0; i < 2; i++) {
int by = 200 + i * 75;
if (cursorIdx == i) {
display.fillRect(180, by, 440, 56, TFT_BLACK);
display.setTextColor(TFT_WHITE, TFT_BLACK);
} else {
display.drawRect(180, by, 440, 56, TFT_BLACK);
display.setTextColor(TFT_BLACK, TFT_WHITE);
}
display.drawString(choices[i], 400, by + 28, 2);
}
}
display.update();
return;
}
if (currentState == STATE_FUGITIVE_TRAP) {
int pIdx = chosenTargetIdx;
display.drawRect(40, 40, 720, 400, TFT_BLACK);
display.setTextDatum(MC_DATUM);
display.drawString(roster[pIdx].name + " [FUGITIVE] — PLANT TRAP", 400, 95, 4);
display.drawString("SELECT DISGUISED TRAP TO SHUFFLE INTO DECK:", 400, 145, 2);
const char* traps[2] = {
"CONTAMINATED RATION (Looks like +2 FUEL -> Infects)",
"RIGGED WIRING (Looks like +1 RADIO -> -2 FUEL)"
};
for (int i = 0; i < 2; i++) {
int by = 195 + i * 75;
if (cursorIdx == i) {
display.fillRect(100, by, 600, 56, TFT_BLACK);
display.setTextColor(TFT_WHITE, TFT_BLACK);
} else {
display.drawRect(100, by, 600, 56, TFT_BLACK);
display.setTextColor(TFT_BLACK, TFT_WHITE);
}
display.drawString(traps[i], 400, by + 28, 2);
}
display.update();
return;
}
if (currentState == STATE_GAME_OVER) {
    bool isCollapse = (endReason == END_PARANOIA_COLLAPSE);
    uint16_t obg = isCollapse ? TFT_BLACK : TFT_WHITE;
    uint16_t ofg = isCollapse ? TFT_WHITE : TFT_BLACK;
    display.fillScreen(obg);
    display.setTextDatum(MC_DATUM);
    display.fillRect(0, 0, 800, 56, ofg);
    display.setTextColor(obg, ofg);
    if (isCollapse) {
      display.drawString("CRITICAL FAILURE // PARANOIA COLLAPSE", 400, 28, 4);
    } else if (endReason == END_FULL_VICTORY) {
      display.drawString("OUTPOST RESCUE // MISSION DEBRIEF", 400, 28, 4);
    } else if (endReason == END_LONE_SURVIVOR) {
      display.drawString("OUTPOST SILENT // NO RESCUE", 400, 28, 4);
    } else if (endReason == END_ASSIMILATION_LOSS) {
      display.drawString("CHOPPER COMPROMISED // ASSIMILATION LOSS", 400, 28, 4);
    } else {
      display.drawString("GENERATOR DEAD // FREEZE LOSS", 400, 28, 4);
    }
    // Clear winner headline
    display.setTextColor(ofg, obg);
    display.drawRect(40, 66, 720, 56, ofg);
    display.drawRect(42, 68, 716, 52, ofg);
    display.drawString(winnerHeadline(), 400, 94, 4);
    if (isCollapse) {
      display.drawString("OUTPOST EMPTY - 0 INFECTED PRESENT.", 400, 140, 2);
    } else {
      display.drawString("INITIAL INFECTED ROLLED: " + String(initialInfectedCount), 400, 140, 2);
    }
    // Per-player result: winners are filled
    for (int i = 0; i < playerCount; i++) {
      int ry = 166 + i * 52;
      bool won = playerWon(i);
      String roleStr = roster[i].isInfected ? "[INFECTED]" : "[HUMAN]";
      String line = roster[i].name + " " + roleStr + " - " + getAgendaName(roster[i].agenda);
      if (won) {
        display.fillRect(50, ry, 700, 44, ofg);
        display.setTextColor(obg, ofg);
      } else {
        display.drawRect(50, ry, 700, 44, ofg);
        display.setTextColor(ofg, obg);
      }
      display.drawString(line, 380, ry + 22, 2);
      display.drawString(won ? "WINS" : "LOSES", 700, ry + 22, 2);
    }
    display.setTextColor(ofg, obg);
    if (isSoloMode) {
      int cy = 166 + playerCount * 52;
      bool cw = (endReason == END_FULL_VICTORY) ? !cmdInfected
              : (endReason == END_ASSIMILATION_LOSS) ? cmdInfected : false;
      String cl = String("STATION COMMANDER ") + (cmdInfected ? "[INFECTED]" : "[HUMAN]") + " - " + getAgendaName(commanderAgenda);
      if (cw) { display.fillRect(50, cy, 700, 44, ofg); display.setTextColor(obg, ofg); }
      else { display.drawRect(50, cy, 700, 44, ofg); display.setTextColor(ofg, obg); }
      display.drawString(cl, 380, cy + 22, 2);
      display.drawString(cw ? "WINS" : "LOSES", 700, cy + 22, 2);
      display.setTextColor(ofg, obg);
    }
    display.drawString("[PRESS SELECT TO RETURN TO TITLE]", 400, 445, 2);
    display.update();
    return;
  }
  // ==========================================================================
  // ==========================================================================
// STANDARD HUD LAYOUT (800x480): Top Header + Suspects + Cards + Status Bar
// ==========================================================================
// 1. Top Header Bar (y: 0..48)
display.fillRect(0, 0, 800, 48, fg);
display.setTextColor(bg, fg);
display.setTextDatum(ML_DATUM);
String hdr = "OUTPOST 31 // DAY " + String(dayCount) + " // PARANOIA: " + getParanoiaLabel();
if (!isSoloMode) hdr += " // CMD: " + roster[activeCommanderIdx].name;
display.drawString(hdr, 150, 24, 2);
  // Restart button (top-left): tap once to arm, tap again within 3 s to confirm
  bool armed = restartArmed && (millis() - restartArmedAt < 3000);
  display.drawRect(8, 8, 128, 32, bg);
  display.setTextDatum(MC_DATUM);
  display.drawString(armed ? "CONFIRM?" : "RESTART", 72, 24, 2);
  display.setTextDatum(ML_DATUM);
// 2. Upper Suspect Zone (y: 60..245)
display.setTextColor(fg, bg);
int slotW = (760 - (playerCount - 1) * 16) / playerCount;
for (int i = 0; i < playerCount; i++) {
int sx = 20 + i * (slotW + 16);
int sy = 60;
int sh = 185;
bool isHighlighted = (currentState == STATE_SELECT_TARGET && cursorIdx == i);
display.drawRect(sx, sy, slotW, sh, fg);
if (isHighlighted) {
display.drawRect(sx - 3, sy - 3, slotW + 6, sh + 6, fg);
display.drawRect(sx - 4, sy - 4, slotW + 8, sh + 8, fg);
}
display.setTextDatum(MC_DATUM);
String stTag = "[OK]";
if (roster[i].status == STATUS_TESTED_CLEAN) stTag = "[HUMAN]";
else if (roster[i].status == STATUS_LOCKED) stTag = "[LOCKED]";
else if (roster[i].status == STATUS_FUGITIVE) stTag = "[FUGITIVE]";
else if (roster[i].status == STATUS_DEAD) stTag = "[DEAD]";
display.drawString(roster[i].name + " " + stTag, sx + slotW / 2, sy + 18, 2);
drawPortrait(i, sx + (slotW - 72) / 2, sy + 36, 72, 108, roster[i].status);
display.drawRect(sx + 8, sy + 152, slotW - 16, 24, fg);
display.drawString(roster[i].clue, sx + slotW / 2, sy + 164, 2);
}
// 3. Middle Action Zone (y: 260..415)
if (currentState == STATE_DRAFT_CARD || currentState == STATE_SELECT_TARGET) {
for (int c = 0; c < 2; c++) {
int cx = 30 + c * 380;
int cy = 262;
int cw = 360;
int ch = 150;
bool selected = (currentState == STATE_DRAFT_CARD && cursorIdx == c) ||
(currentState == STATE_SELECT_TARGET && chosenCardIdx == c);
display.drawRect(cx, cy, cw, ch, fg);
if (selected) {
display.drawRect(cx - 3, cy - 3, cw + 6, ch + 6, fg);
display.fillRect(cx + 12, cy - 10, 110, 20, fg);
display.setTextColor(bg, fg);
display.setTextDatum(MC_DATUM);
display.drawString(c == 0 ? "ACTION A" : "ACTION B", cx + 67, cy, 2);
display.setTextColor(fg, bg);
}
display.setTextDatum(MC_DATUM);
display.drawString(getCardTitle(hand[c].type), cx + cw / 2, cy + 55, 4);
display.drawString(getCardSubtitle(hand[c].type), cx + cw / 2, cy + 105, 2);
}
} else {
// Event / Result / Blood Reveal Banner Box
display.drawRect(30, 262, 740, 150, fg);
display.drawRect(34, 266, 732, 142, fg);
display.setTextDatum(MC_DATUM);
display.drawString(bannerTitle, 400, 298, 4);
display.drawString(bannerBody1, 400, 340, 2);
display.drawString(bannerBody2, 400, 370, 2);
display.drawString("[PRESS SELECT]", 400, 398, 2);
}
// 4. Bottom Status Bar (y: 430..480)
display.drawLine(0, 428, 800, 428, fg);
display.setTextDatum(ML_DATUM);
drawHudIcon(ICON_RADIO, 20, 444, fg);
display.drawString("RADIO: " + String(radioProgress) + "/5", 44, 452, 2);
drawHudIcon(ICON_FUEL, 210, 444, fg);
display.drawString("FUEL: " + String(fuelCount), 234, 452, 2);
drawHudIcon(ICON_DECK, 370, 444, fg);
display.drawString("DECK: " + String(deckSize), 394, 452, 2);
// Full paranoia readout, always visible
  display.setTextColor(fg, bg);
  display.setTextDatum(ML_DATUM);
  display.drawString("PARANOIA: " + String(paranoiaLevel) + "/5 " + getParanoiaLabel(), 560, 452, 2);
display.update();
}
// ============================================================================
// TARGET ELIGIBILITY CHECKS
// ============================================================================
bool isTargetEligible(int idx, CardType cType) {
if (cType == CARD_SHED_KEY) {
return (roster[idx].status == STATUS_LOCKED);
}
if (cType == CARD_FLAMETHROWER) {
// Can hunt Fugitive or eliminate any living suspect
return (roster[idx].status != STATUS_DEAD);
}
// Repair, Scavenge, Blood Test, Lockdown require active unlocked suspect
return (roster[idx].status == STATUS_OK || roster[idx].status == STATUS_TESTED_CLEAN);
}
int findFirstEligibleTarget(CardType cType) {
for (int i = 0; i < playerCount; i++) {
if (isTargetEligible(i, cType)) return i;
}
return -1;
}
int findNextEligibleTarget(int current, int dir, CardType cType) {
for (int step = 1; step <= playerCount; step++) {
int next = (current + dir * step + playerCount) % playerCount;
if (isTargetEligible(next, cType)) return next;
}
return current;
}
// ============================================================================
// INPUT HANDLING
// ============================================================================
void handleButton(int btn) {
if (btn == BTN_UP || btn == BTN_DOWN) {
playClick();
int dir = (btn == BTN_UP) ? -1 : 1;
if (currentState == STATE_TITLE) {
cursorIdx = (cursorIdx + dir + 4) % 4;
renderScreen();
} else if (currentState == STATE_DRAFT_CARD) {
cursorIdx = 1 - cursorIdx;
renderScreen();
} else if (currentState == STATE_SELECT_TARGET) {
cursorIdx = findNextEligibleTarget(cursorIdx, dir, hand[chosenCardIdx].type);
renderScreen();
} else if (currentState == STATE_TASK_INPUT && (isSoloMode ? cmdInfected : roster[chosenTargetIdx].isInfected)) {
cursorIdx = 1 - cursorIdx;
renderScreen();
} else if (currentState == STATE_FUGITIVE_TRAP) {
cursorIdx = 1 - cursorIdx;
renderScreen();
}
return;
}
if (btn == BTN_SELECT) {
playConfirm();
if (currentState == STATE_TITLE) {
if (cursorIdx == 0) {
isSoloMode = true;
playerCount = 3;
} else {
isSoloMode = false;
playerCount = cursorIdx + 1; // 2, 3, or 4 players
}
initNewGame();
renderScreen();
} else if (currentState == STATE_PRIVACY_ROLE) {
currentState = STATE_SHOW_ROLE;
renderScreen();
} else if (currentState == STATE_SHOW_ROLE && isSoloMode) {
      startTurn();
      renderScreen();
    } else if (currentState == STATE_SHOW_ROLE) {
revealCursorIdx++;
if (revealCursorIdx < playerCount) {
currentState = STATE_PRIVACY_ROLE;
renderScreen();
} else {
startTurn();
renderScreen();
}
} else if (currentState == STATE_PRIVACY_TASK) {
      currentState = privacyNext;
      renderScreen();
    } else if (currentState == STATE_EVENT_BANNER) {
drawTwoCardsForTurn();
renderScreen();
} else if (currentState == STATE_DRAFT_CARD) {
chosenCardIdx = cursorIdx;
CardType cType = hand[chosenCardIdx].type;
int firstTarget = findFirstEligibleTarget(cType);
if (firstTarget == -1) {
bannerTitle = "NO VALID TARGET!";
bannerBody1 = "CARD DISCARDED WITHOUT EFFECT.";
bannerBody2 = "DAY ADVANCES.";
currentState = STATE_TURN_RESULT;
renderScreen();
} else {
cursorIdx = firstTarget;
currentState = STATE_SELECT_TARGET;
renderScreen();
}
} else if (currentState == STATE_SELECT_TARGET) {
chosenTargetIdx = cursorIdx;
CardType cType = hand[chosenCardIdx].type;
bool isTask = (cType == CARD_REPAIR_RADIO ||
cType == CARD_SCAVENGE_FUEL ||
cType == CARD_TRAP_CONTAM_RATION ||
cType == CARD_TRAP_RIGGED_WIRE);
if (isTask) {
if (isSoloMode) {
if (cmdInfected) { cursorIdx = 0; currentState = STATE_TASK_INPUT; }
          else resolveTaskExecution(chosenTargetIdx, false);
renderScreen();
} else {
cursorIdx = 0;
enterPrivacy(chosenTargetIdx, STATE_TASK_INPUT);
renderScreen();
}
} else {
resolveTargetedCard(chosenTargetIdx);
renderScreen();
}
} else if (currentState == STATE_TASK_INPUT) {
bool sab = ((isSoloMode ? cmdInfected : roster[chosenTargetIdx].isInfected) && cursorIdx == 1);
resolveTaskExecution(chosenTargetIdx, sab);
renderScreen();
} else if (currentState == STATE_FUGITIVE_TRAP) {
CardType trap = (cursorIdx == 0) ? CARD_TRAP_CONTAM_RATION : CARD_TRAP_RIGGED_WIRE;
insertTrapNearTop(trap);
bannerTitle = "TRAP PLANTED IN DECK";
bannerBody1 = "PASS DEVICE BACK TO OUTPOST.";
bannerBody2 = "THE HUNT CONTINUES...";
currentState = STATE_EVENT_BANNER;
renderScreen();
} else if (currentState == STATE_BLOOD_REVEAL || currentState == STATE_TURN_RESULT) {
      if (isSoloMode && !aiRoundDone) {
        aiRoundDone = true;
        soloCrewRound(lastAssignedIdx);
        bannerTitle = "CREW ACTIONS";
        bannerBody1 = crewSummary();
        bannerBody2 = "DAY " + String(dayCount) + " ENDS";
        currentState = STATE_TURN_RESULT;
        renderScreen();
        return;
      }
      aiRoundDone = false;
invertShockScreen = false;
dayCount++;
if (!isSoloMode) {
// Rotate active commander to next non-locked, non-dead human player
for (int s = 1; s <= playerCount; s++) {
int cand = (activeCommanderIdx + s) % playerCount;
if (roster[cand].status == STATUS_OK || roster[cand].status == STATUS_TESTED_CLEAN) {
activeCommanderIdx = cand;
break;
}
}
}
startTurn();
renderScreen();
} else if (currentState == STATE_GAME_OVER) {
      clearSave();
invertShockScreen = false;
cursorIdx = 0;
currentState = STATE_TITLE;
renderScreen();
}
}
}
// ============================================================================
// ARDUINO SETUP & LOOP
// ============================================================================
// ============================================================================
// WINNER RESOLUTION (end screen)
// ============================================================================
bool isUncontained(int i) {
  return roster[i].isInfected &&
         (roster[i].status == STATUS_OK || roster[i].status == STATUS_TESTED_CLEAN || roster[i].status == STATUS_FUGITIVE);
}

bool playerWon(int i) {
  switch (endReason) {
    case END_FULL_VICTORY:      return !roster[i].isInfected;
    case END_ASSIMILATION_LOSS: return isUncontained(i);
    case END_LONE_SURVIVOR:     return roster[i].status != STATUS_DEAD;
    default:                    return false;
  }
}

String winnerHeadline() {
  switch (endReason) {
    case END_FULL_VICTORY:
      return "WINNER: HUMAN CREW";
    case END_ASSIMILATION_LOSS:
      if (isSoloMode && cmdInfected) return "WINNER: INFECTED - STATION COMMANDER";
      for (int i = 0; i < playerCount; i++) if (isUncontained(i)) return "WINNER: INFECTED - " + roster[i].name;
      return "WINNER: INFECTED";
    case END_LONE_SURVIVOR:
      for (int i = 0; i < playerCount; i++) if (roster[i].status != STATUS_DEAD) return "WINNER: " + roster[i].name + " (LAST)";
      return "NO WINNER - NO SURVIVORS";
    case END_FREEZE_LOSS:
      return "NO WINNER - GENERATOR DEAD";
    case END_PARANOIA_COLLAPSE:
      return "NO WINNER - TEAM DESTROYED";
  }
  return "NO WINNER";
}

// ============================================================================
// SAVE / RESUME (flash via Preferences, restored after deep sleep)
// ============================================================================
#define SAVE_MAGIC 0xB10D7E57

struct SavedMember {
  uint8_t status;
  uint8_t agenda;
  bool isInfected;
  bool everSabotaged;
  int sabotageCount;
  char clue[24];
  char act[24];
};

struct SaveBlob {
  uint32_t magic;
  int state;
  bool solo;
  int playerCount;
  int initialInfectedCount;
  int dayCount, radio, fuel, para;
  int cursor, chosenCard, chosenTarget, commander, reveal, privNext, privIdx;
  bool invert;
  int endReason;
  int cmdAgenda;
  bool cmdInfected;
  int lastAssigned;
  bool aiDone;
  SavedMember members[4];
  ActionCard deck[24];
  int deckSize;
  ActionCard hand[2];
  char bT[48], b1[48], b2[48];
};

bool waitRelease = false;      // ignore SELECT until released after wake
bool selDown = false;
bool longFired = false;
unsigned long selStart = 0;
unsigned long lastTouchTime = 0;

void setRosterNames() {
  const char* soloNames[3] = { "MECH. VANCE", "MEDIC BLAIR", "PILOT MAC" };
  const char* mpNames[4]   = { "PLAYER 1", "PLAYER 2", "PLAYER 3", "PLAYER 4" };
  for (int i = 0; i < playerCount; i++) roster[i].name = isSoloMode ? soloNames[i] : mpNames[i];
}

bool saveGame() {
  SaveBlob b;
  memset(&b, 0, sizeof(b));
  b.magic = SAVE_MAGIC;
  b.state = (int)currentState;
  b.solo = isSoloMode;
  b.playerCount = playerCount;
  b.initialInfectedCount = initialInfectedCount;
  b.dayCount = dayCount; b.radio = radioProgress; b.fuel = fuelCount; b.para = paranoiaLevel;
  b.cursor = cursorIdx; b.chosenCard = chosenCardIdx; b.chosenTarget = chosenTargetIdx;
  b.commander = activeCommanderIdx; b.reveal = revealCursorIdx;
  b.privNext = (int)privacyNext; b.privIdx = privacyPlayerIdx;
  b.invert = invertShockScreen; b.endReason = (int)endReason; b.cmdAgenda = (int)commanderAgenda; b.cmdInfected = cmdInfected; b.lastAssigned = lastAssignedIdx; b.aiDone = aiRoundDone;
  for (int i = 0; i < playerCount; i++) {
    SavedMember &m = b.members[i];
    m.status = (uint8_t)roster[i].status;
    m.agenda = (uint8_t)roster[i].agenda;
    m.isInfected = roster[i].isInfected;
    m.everSabotaged = roster[i].everSabotaged;
    m.sabotageCount = roster[i].sabotageCount;
    roster[i].clue.toCharArray(m.clue, sizeof(m.clue));
    roster[i].act.toCharArray(m.act, sizeof(m.act));
  }
  memcpy(b.deck, deck, sizeof(deck));
  b.deckSize = deckSize;
  memcpy(b.hand, hand, sizeof(hand));
  bannerTitle.toCharArray(b.bT, sizeof(b.bT));
  bannerBody1.toCharArray(b.b1, sizeof(b.b1));
  bannerBody2.toCharArray(b.b2, sizeof(b.b2));
  Preferences prefs;
  prefs.begin("bloodtest", false);
  size_t w = prefs.putBytes("save", &b, sizeof(b));
  prefs.end();
  return w == sizeof(b);
}

bool loadGame() {
  SaveBlob b;
  Preferences prefs;
  prefs.begin("bloodtest", true);
  size_t len = prefs.getBytes("save", &b, sizeof(b));
  prefs.end();
  if (len != sizeof(b) || b.magic != SAVE_MAGIC) return false;
  currentState = (GameState)b.state;
  isSoloMode = b.solo;
  playerCount = b.playerCount;
  initialInfectedCount = b.initialInfectedCount;
  dayCount = b.dayCount; radioProgress = b.radio; fuelCount = b.fuel; paranoiaLevel = b.para;
  cursorIdx = b.cursor; chosenCardIdx = b.chosenCard; chosenTargetIdx = b.chosenTarget;
  activeCommanderIdx = b.commander; revealCursorIdx = b.reveal;
  privacyNext = (GameState)b.privNext; privacyPlayerIdx = b.privIdx;
  invertShockScreen = b.invert; endReason = (EndType)b.endReason; commanderAgenda = (AgendaType)b.cmdAgenda; cmdInfected = b.cmdInfected; lastAssignedIdx = b.lastAssigned; aiRoundDone = b.aiDone;
  setRosterNames();
  for (int i = 0; i < playerCount; i++) {
    const SavedMember &m = b.members[i];
    roster[i].status = (MemberStatus)m.status;
    roster[i].agenda = (AgendaType)m.agenda;
    roster[i].isInfected = m.isInfected;
    roster[i].everSabotaged = m.everSabotaged;
    roster[i].sabotageCount = m.sabotageCount;
    roster[i].clue = String(m.clue);
    roster[i].act = String(m.act);
  }
  memcpy(deck, b.deck, sizeof(deck));
  deckSize = b.deckSize;
  memcpy(hand, b.hand, sizeof(hand));
  bannerTitle = String(b.bT);
  bannerBody1 = String(b.b1);
  bannerBody2 = String(b.b2);
  return true;
}

void clearSave() {
  Preferences prefs;
  prefs.begin("bloodtest", false);
  prefs.remove("save");
  prefs.end();
}

// ============================================================================
// SLEEP SCREENS & SLEEP SEQUENCE
// ============================================================================
void playSleepTone() {
  for (int f = 1000; f >= 300; f -= 150) {
    tone(BUZZER_PIN, f, 90);
    delay(110);
  }
  noTone(BUZZER_PIN);
}

void drawSleepNotice() {
  display.fillScreen(TFT_WHITE);
  display.drawRect(160, 180, 480, 120, TFT_BLACK);
  display.setTextDatum(MC_DATUM);
  display.setTextColor(TFT_BLACK, TFT_WHITE);
  display.drawString("GOING TO SLEEP...", 400, 240, 4);
  display.update();
}

// Game wallpaper drawn with primitives (no bitmap dependency)
void drawWallpaper() {
  display.fillScreen(TFT_BLACK);
  for (int i = 0; i < 120; i++) {
    int x = (i * 379 + 41) % 800;
    int y = (i * 157 + 23) % 340;
    display.fillRect(x, y, 2, 2, TFT_WHITE);
  }
  display.fillCircle(680, 90, 40, TFT_WHITE);
  display.fillCircle(696, 78, 36, TFT_BLACK);
  display.fillTriangle(0, 380, 180, 250, 360, 380, TFT_WHITE);
  display.fillTriangle(260, 380, 470, 220, 680, 380, TFT_WHITE);
  display.fillTriangle(560, 380, 720, 280, 800, 380, TFT_WHITE);
  display.fillRect(0, 380, 800, 100, TFT_BLACK);
  display.drawLine(0, 380, 800, 380, TFT_WHITE);
  display.setTextDatum(ML_DATUM);
  display.setTextColor(TFT_WHITE, TFT_BLACK);
  display.drawString("BLOOD TEST // OUTPOST 31", 40, 40, 4);
  display.setTextDatum(MC_DATUM);
  display.drawString("SLEEPING  -  PRESS SELECT TO WAKE", 400, 440, 2);
  display.update();
}

void enterSleep() {
  playSleepTone();
  drawSleepNotice();
  if (currentState != STATE_TITLE && currentState != STATE_GAME_OVER) {
    saveGame();
  }
  drawWallpaper();
  while (digitalRead(BTN_SELECT) == LOW) delay(10);   // let go so the wake press is clean
  delay(200);
  gpio_hold_en(GPIO_NUM_4);                           // keep SELECT pull-up during sleep
  esp_sleep_enable_ext1_wakeup(1ULL << GPIO_NUM_4, ESP_EXT1_WAKEUP_ANY_LOW);
  esp_deep_sleep_start();
}

// ============================================================================
// TOUCH INPUT (GT911 via Larry Bank's bb_captouch)
// Pins from the reTerminal Sticky docs: SDA GPIO3, SCL GPIO2, RESET GPIO41, INT GPIO21,
// touch power enable GPIO42 (active HIGH), power hold GPIO45, power lock GPIO46.
// ============================================================================
#define TOUCH_SDA       3
#define TOUCH_SCL       2
#define TOUCH_RESET     41
#define TOUCH_INT       21
#define TOUCH_POWER_EN  42
#define POWER_HOLD      45
#define POWER_LOCK      46

BBCapTouch touch;
bool touchReady = false;
bool touchWasDown = false;

void keepPowerOn() {
  pinMode(POWER_HOLD, OUTPUT);  digitalWrite(POWER_HOLD, HIGH);
  pinMode(POWER_LOCK, OUTPUT);  digitalWrite(POWER_LOCK, HIGH);
  pinMode(TOUCH_POWER_EN, OUTPUT); digitalWrite(TOUCH_POWER_EN, HIGH);
  delay(200);
}

bool initTouch() {
  int rc = touch.init(TOUCH_SDA, TOUCH_SCL, TOUCH_RESET, TOUCH_INT, 400000, &Wire);
  return (rc == CT_SUCCESS) && (touch.sensorType() == CT_TYPE_GT911);
}

// Returns true once per tap (on first contact), with x,y in 800x480 landscape.
bool readTouch(int &x, int &y) {
  if (!touchReady) return false;
  TOUCHINFO ti;
  bool down = (touch.getSamples(&ti) == 1 && ti.count > 0);
  if (!down) { touchWasDown = false; return false; }
  if (touchWasDown) return false;
  touchWasDown = true;
  int rx = ti.x[0];   // raw portrait values (480 wide x 800 tall)
  int ry = ti.y[0];
  x = 799 - ry;       // swap axes and rotate 180 degrees
  y = 479 - rx;
  if (x < 0) x = 0; if (x > 799) x = 799;
  if (y < 0) y = 0; if (y > 479) y = 479;
  return true;
}

// Restart from the HUD: same mode, fresh game
bool inHudState() {
  switch (currentState) {
    case STATE_TITLE: case STATE_PRIVACY_ROLE: case STATE_PRIVACY_TASK: case STATE_SHOW_ROLE:
    case STATE_TASK_INPUT: case STATE_FUGITIVE_TRAP: case STATE_GAME_OVER:
      return false;
    default:
      return true;
  }
}

void restartGame() {
  clearSave();
  restartArmed = false;
  invertShockScreen = false;
  initNewGame();
  renderScreen();
}

int slotWidth() { return (760 - (playerCount - 1) * 16) / playerCount; }

// Tap an element to move the cursor to it; tap it again to confirm (same as UP/DOWN + SELECT)
void handleTouch(int x, int y) {
  if (inHudState() && y < 48 && x >= 8 && x < 136) {
    unsigned long now = millis();
    if (restartArmed && now - restartArmedAt < 3000) {
      restartGame();
    } else {
      restartArmed = true;
      restartArmedAt = now;
      renderScreen();
    }
    return;
  }
  int hit = -1;
  if (currentState == STATE_TITLE) {
    for (int i = 0; i < 4; i++) { int by = 180 + i * 62; if (x >= 160 && x < 640 && y >= by && y < by + 48) hit = i; }
  } else if (currentState == STATE_DRAFT_CARD) {
    for (int c = 0; c < 2; c++) { int cx = 30 + c * 380; if (x >= cx && x < cx + 360 && y >= 262 && y < 412) hit = c; }
  } else if (currentState == STATE_SELECT_TARGET) {
    int sw = slotWidth();
    for (int i = 0; i < playerCount; i++) {
      int sx = 20 + i * (sw + 16);
      if (x >= sx && x < sx + sw && y >= 60 && y < 245) hit = i;
    }
    if (hit >= 0 && !isTargetEligible(hit, hand[chosenCardIdx].type)) return;
  } else if (currentState == STATE_TASK_INPUT && (isSoloMode ? cmdInfected : roster[chosenTargetIdx].isInfected)) {
    for (int i = 0; i < 2; i++) { int by = 200 + i * 75; if (x >= 180 && x < 620 && y >= by && y < by + 56) hit = i; }
  } else if (currentState == STATE_FUGITIVE_TRAP) {
    for (int i = 0; i < 2; i++) { int by = 195 + i * 75; if (x >= 100 && x < 700 && y >= by && y < by + 56) hit = i; }
  } else {
    handleButton(BTN_SELECT);   // banners, curtains, dossiers, game over: any tap continues
    return;
  }
  if (hit < 0) return;
  if (hit == cursorIdx) handleButton(BTN_SELECT);
  else { cursorIdx = hit; renderScreen(); }
}

// ============================================================================
// ARDUINO SETUP & LOOP
// ============================================================================
void setup() {
  Serial.begin(115200);
  keepPowerOn();
  gpio_hold_dis(GPIO_NUM_4);
  pinMode(BTN_SELECT, INPUT_PULLUP);
  pinMode(BTN_UP, INPUT_PULLUP);
  pinMode(BTN_DOWN, INPUT_PULLUP);
  pinMode(BUZZER_PIN, OUTPUT);
  randomSeed(esp_random());
  display.begin();
  display.fillScreen(TFT_WHITE);
  touchReady = initTouch();
  if (!touchReady) Serial.println("Touch init failed (check bb_captouch / GT911 wiring)");
  if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT1 && loadGame()) {
    waitRelease = true;      // the wake press must not count as a button action
    renderScreen();          // resume exactly where the game was saved
  } else {
    renderScreen();          // cold boot: title screen
  }
}

void loop() {
  unsigned long now = millis();
  bool selNow = (digitalRead(BTN_SELECT) == LOW);

  if (waitRelease) {
    if (!selNow) waitRelease = false;
    delay(10);
    return;
  }

  // SELECT: short press confirms on release, long press sleeps
  if (selNow && !selDown) { selDown = true; longFired = false; selStart = now; }
  if (selNow && selDown && !longFired && now - selStart >= BTN_LONG_MS) {
    longFired = true;
    enterSleep();            // does not return
  }
  if (!selNow && selDown) {
    selDown = false;
    if (!longFired && now - selStart >= DEBOUNCE_MS) {
      lastBtnTime = now;
      handleButton(BTN_SELECT);
    }
  }

  if (!selDown && now - lastBtnTime > DEBOUNCE_MS) {
    if (digitalRead(BTN_UP) == LOW) {
      lastBtnTime = now;
      handleButton(BTN_UP);
    } else if (digitalRead(BTN_DOWN) == LOW) {
      lastBtnTime = now;
      handleButton(BTN_DOWN);
    }
  }

#if TOUCH_ENABLED
  int tx = 0, ty = 0;
  if (!selDown && now - lastTouchTime > 250 && readTouch(tx, ty)) {
    lastTouchTime = now;
    handleTouch(tx, ty);
  }
#endif
  delay(10);
}
