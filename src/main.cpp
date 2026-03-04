#include <M5Unified.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include "config.h"

// ============================================================
//  Data structures
// ============================================================

struct ContestResult {
    char name[48];
    int oldRating;
    int newRating;
    int rank;
};

struct CFData {
    int currentRating = 0;
    int maxRating = 0;
    char rank[24] = "";
    int ratingHistory[52];    // last 52 contests for graph
    int historyCount = 0;
    ContestResult recent[5];  // last 5 contests
    int recentCount = 0;
    bool valid = false;
};

struct GHData {
    int contributions[52][7]; // 52 weeks x 7 days
    int totalContribs = 0;
    int currentStreak = 0;
    int longestStreak = 0;
    int weeksLoaded = 0;
    bool valid = false;
};

// ============================================================
//  Globals
// ============================================================

CFData cf;
GHData gh;

int currentScreen = 0;
const int SCREEN_COUNT = 4;
unsigned long lastRefresh = 0;
unsigned long lastScreenChange = 0;
const unsigned long SLIDESHOW_INTERVAL = 10000; // 10 seconds per screen
int touchStartX = -1;

// Color palette
const uint16_t BG_COLOR      = 0x1082;  // dark navy
const uint16_t TEXT_COLOR     = 0xFFFF;
const uint16_t DIM_COLOR      = 0x8410;
const uint16_t ACCENT_COLOR   = 0x07E0;  // green
const uint16_t NEGATIVE_COLOR = 0xF800;  // red
const uint16_t GRAPH_COLOR    = 0x07FF;  // cyan
const uint16_t HEADER_BG      = 0x0861;

// GitHub heatmap colors (4 levels)
const uint16_t GH_COLORS[5] = {0x2104, 0x0340, 0x0580, 0x07C0, 0x07E0};

// ============================================================
//  Networking helpers
// ============================================================

String httpGet(const char* url, const char* authHeader = nullptr) {
    HTTPClient http;
    http.begin(url);
    http.setTimeout(10000);
    if (authHeader) http.addHeader("Authorization", authHeader);
    http.addHeader("User-Agent", "M5Stack-Tracker");

    int code = http.GET();
    String payload = "";
    if (code == HTTP_CODE_OK) {
        payload = http.getString();
    } else {
        Serial.printf("HTTP GET failed: %d for %s\n", code, url);
    }
    http.end();
    return payload;
}

// ============================================================
//  Codeforces API
// ============================================================

void fetchCFData() {
    // User info
    String url = "https://codeforces.com/api/user.info?handles=" + String(CF_HANDLE);
    String resp = httpGet(url.c_str());

    if (resp.length() > 0) {
        JsonDocument doc;
        if (!deserializeJson(doc, resp) && doc["status"] == "OK") {
            JsonObject user = doc["result"][0].as<JsonObject>();
            cf.currentRating = user["rating"] | 0;
            cf.maxRating = user["maxRating"] | 0;
            strlcpy(cf.rank, user["rank"] | "unrated", sizeof(cf.rank));
        }
    }

    // Rating history
    url = "https://codeforces.com/api/user.rating?handle=" + String(CF_HANDLE);
    resp = httpGet(url.c_str());

    if (resp.length() > 0) {
        JsonDocument doc;
        if (!deserializeJson(doc, resp) && doc["status"] == "OK") {
            auto results = doc["result"].as<JsonArray>();
            int total = results.size();

            // Store last 52 for graph
            cf.historyCount = min(total, 52);
            int startIdx = total - cf.historyCount;
            for (int i = 0; i < cf.historyCount; i++) {
                cf.ratingHistory[i] = results[startIdx + i]["newRating"] | 0;
            }

            // Store last 5 for recent results
            cf.recentCount = min(total, 5);
            for (int i = 0; i < cf.recentCount; i++) {
                int idx = total - cf.recentCount + i;
                JsonObject c = results[idx].as<JsonObject>();
                strlcpy(cf.recent[i].name, c["contestName"] | "???", sizeof(cf.recent[i].name));
                cf.recent[i].oldRating = c["oldRating"] | 0;
                cf.recent[i].newRating = c["newRating"] | 0;
                cf.recent[i].rank = c["rank"] | 0;
            }
            cf.valid = true;
        }
    }
}

// ============================================================
//  GitHub API (using contributions GraphQL-like endpoint)
//  We use the public contributions calendar scraper API
// ============================================================

void fetchGHData() {
    String url = "https://github-contributions-api.jogruber.de/v4/"
                 + String(GH_USERNAME) + "?y=last";
    String resp = httpGet(url.c_str());

    if (resp.length() > 0) {
        JsonDocument doc;
        if (!deserializeJson(doc, resp)) {
            gh.totalContribs = doc["total"]["lastYear"] | 0;

            // Parse contributions array
            auto contribs = doc["contributions"].as<JsonArray>();
            memset(gh.contributions, 0, sizeof(gh.contributions));

            // The API returns an array of {date, count, level} sorted by date
            int dayCount = 0;
            for (auto entry : contribs) {
                dayCount++;
            }

            // Fill the 52x7 grid (most recent 364 days)
            int start = max(0, dayCount - 364);
            int i = 0;
            int idx = 0;
            for (auto entry : contribs) {
                if (idx >= start) {
                    int week = i / 7;
                    int day = i % 7;
                    if (week < 52) {
                        gh.contributions[week][day] = entry["level"] | 0;
                    }
                    i++;
                }
                idx++;
            }
            gh.weeksLoaded = min(52, (i + 6) / 7);

            // Calculate streaks
            gh.currentStreak = 0;
            gh.longestStreak = 0;
            int streak = 0;
            bool countingCurrent = true;

            // Walk backwards through contributions
            for (int d = dayCount - 1; d >= 0; d--) {
                int cnt = 0;
                idx = 0;
                for (auto entry : contribs) {
                    if (idx == d) {
                        cnt = entry["count"] | 0;
                        break;
                    }
                    idx++;
                }
                if (cnt > 0) {
                    streak++;
                    if (countingCurrent) gh.currentStreak = streak;
                    gh.longestStreak = max(gh.longestStreak, streak);
                } else {
                    countingCurrent = false;
                    streak = 0;
                }
            }

            gh.valid = true;
        }
    }
}

// ============================================================
//  Drawing helpers
// ============================================================

void drawHeader(const char* title) {
    M5.Lcd.fillRect(0, 0, 320, 28, HEADER_BG);
    M5.Lcd.setTextColor(ACCENT_COLOR);
    M5.Lcd.setTextSize(1);
    M5.Lcd.setFont(&fonts::Font2);
    M5.Lcd.drawString(title, 8, 6);

    // Page indicator dots
    for (int i = 0; i < SCREEN_COUNT; i++) {
        uint16_t c = (i == currentScreen) ? ACCENT_COLOR : DIM_COLOR;
        M5.Lcd.fillCircle(280 + i * 12, 14, 3, c);
    }
}

uint16_t cfRatingColor(int rating) {
    if (rating >= 2400) return 0xF800;       // red - grandmaster
    if (rating >= 2100) return 0xFBE0;       // orange - master
    if (rating >= 1900) return 0xD01F;       // violet - candidate master
    if (rating >= 1600) return 0x001F;       // blue - expert
    if (rating >= 1400) return 0x07FF;       // cyan - specialist
    if (rating >= 1200) return ACCENT_COLOR; // green - pupil
    return DIM_COLOR;                         // gray - newbie
}

// ============================================================
//  Screen 0: CF Rating + Graph
// ============================================================

void drawCFRatingScreen() {
    drawHeader("CODEFORCES RATING");

    if (!cf.valid) {
        M5.Lcd.setTextColor(DIM_COLOR);
        M5.Lcd.drawString("Loading...", 120, 120);
        return;
    }

    // Current rating big
    M5.Lcd.setFont(&fonts::Font4);
    M5.Lcd.setTextColor(cfRatingColor(cf.currentRating));
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", cf.currentRating);
    M5.Lcd.drawString(buf, 20, 36);

    // Rank + max
    M5.Lcd.setFont(&fonts::Font2);
    M5.Lcd.setTextColor(DIM_COLOR);
    snprintf(buf, sizeof(buf), "%s  (max: %d)", cf.rank, cf.maxRating);
    M5.Lcd.drawString(buf, 20, 68);

    // Rating delta from last contest
    if (cf.recentCount > 0) {
        int delta = cf.recent[cf.recentCount - 1].newRating -
                    cf.recent[cf.recentCount - 1].oldRating;
        M5.Lcd.setTextColor(delta >= 0 ? ACCENT_COLOR : NEGATIVE_COLOR);
        snprintf(buf, sizeof(buf), "%s%d last contest",
                 delta >= 0 ? "+" : "", delta);
        M5.Lcd.drawString(buf, 20, 88);
    }

    // Mini rating graph
    if (cf.historyCount > 1) {
        int gx = 15, gy = 110, gw = 290, gh_h = 110;
        M5.Lcd.drawRect(gx, gy, gw, gh_h, DIM_COLOR);

        // Find min/max for scaling
        int minR = 4000, maxR = 0;
        for (int i = 0; i < cf.historyCount; i++) {
            minR = min(minR, cf.ratingHistory[i]);
            maxR = max(maxR, cf.ratingHistory[i]);
        }
        int padding = 50;
        minR -= padding;
        maxR += padding;
        float rangeR = max(1, maxR - minR);

        // Draw rating tier lines
        int tiers[] = {1200, 1400, 1600, 1900, 2100, 2400};
        for (int t : tiers) {
            if (t >= minR && t <= maxR) {
                int y = gy + gh_h - (int)((t - minR) / rangeR * gh_h);
                M5.Lcd.drawFastHLine(gx, y, gw, 0x2104);
            }
        }

        // Draw line graph
        float step = (float)gw / (cf.historyCount - 1);
        for (int i = 1; i < cf.historyCount; i++) {
            int x0 = gx + (int)((i - 1) * step);
            int y0 = gy + gh_h - (int)((cf.ratingHistory[i - 1] - minR) / rangeR * gh_h);
            int x1 = gx + (int)(i * step);
            int y1 = gy + gh_h - (int)((cf.ratingHistory[i] - minR) / rangeR * gh_h);
            M5.Lcd.drawLine(x0, y0, x1, y1, GRAPH_COLOR);
        }
    }
}

// ============================================================
//  Screen 1: CF Recent Contests
// ============================================================

void drawCFRecentScreen() {
    drawHeader("RECENT CONTESTS");

    if (!cf.valid || cf.recentCount == 0) {
        M5.Lcd.setTextColor(DIM_COLOR);
        M5.Lcd.drawString("No data", 120, 120);
        return;
    }

    M5.Lcd.setFont(&fonts::Font2);
    int y = 34;

    // Draw most recent first
    for (int i = cf.recentCount - 1; i >= 0; i--) {
        auto& c = cf.recent[i];
        int delta = c.newRating - c.oldRating;

        // Contest name (truncated)
        M5.Lcd.setTextColor(TEXT_COLOR);
        char name[36];
        strlcpy(name, c.name, sizeof(name));
        M5.Lcd.drawString(name, 8, y);

        // Rank
        M5.Lcd.setTextColor(DIM_COLOR);
        char buf[16];
        snprintf(buf, sizeof(buf), "#%d", c.rank);
        M5.Lcd.drawString(buf, 8, y + 18);

        // Rating change
        M5.Lcd.setTextColor(delta >= 0 ? ACCENT_COLOR : NEGATIVE_COLOR);
        snprintf(buf, sizeof(buf), "%s%d", delta >= 0 ? "+" : "", delta);
        M5.Lcd.drawRightString(buf, 280, y + 4, 1);

        // New rating
        M5.Lcd.setTextColor(cfRatingColor(c.newRating));
        snprintf(buf, sizeof(buf), "%d", c.newRating);
        M5.Lcd.drawRightString(buf, 312, y + 4, 1);

        // Divider
        M5.Lcd.drawFastHLine(8, y + 38, 304, 0x2104);
        y += 42;
    }
}

// ============================================================
//  Screen 2: GitHub Contribution Heatmap
// ============================================================

void drawGHHeatmap() {
    drawHeader("GITHUB CONTRIBUTIONS");

    if (!gh.valid) {
        M5.Lcd.setTextColor(DIM_COLOR);
        M5.Lcd.drawString("Loading...", 120, 120);
        return;
    }

    // Total contributions
    M5.Lcd.setFont(&fonts::Font4);
    M5.Lcd.setTextColor(ACCENT_COLOR);
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", gh.totalContribs);
    M5.Lcd.drawString(buf, 16, 32);

    M5.Lcd.setFont(&fonts::Font2);
    M5.Lcd.setTextColor(DIM_COLOR);
    M5.Lcd.drawString("contributions (last year)", 16, 60);

    // Heatmap grid
    int startX = 8, startY = 85;
    int cellSize = 5;
    int gap = 1;

    // Day labels
    const char* days[] = {"M", "W", "F"};
    M5.Lcd.setTextColor(DIM_COLOR);
    M5.Lcd.setFont(&fonts::Font0);
    for (int d = 0; d < 3; d++) {
        M5.Lcd.drawString(days[d], 1, startY + (d * 2 + 1) * (cellSize + gap));
    }

    // Draw cells
    for (int w = 0; w < min(52, gh.weeksLoaded); w++) {
        for (int d = 0; d < 7; d++) {
            int x = startX + 10 + w * (cellSize + gap);
            int y = startY + d * (cellSize + gap);
            int level = gh.contributions[w][d];
            level = constrain(level, 0, 4);
            M5.Lcd.fillRect(x, y, cellSize, cellSize, GH_COLORS[level]);
        }
    }

    // Legend
    int ly = startY + 7 * (cellSize + gap) + 8;
    M5.Lcd.setTextColor(DIM_COLOR);
    M5.Lcd.drawString("Less", 200, ly);
    for (int i = 0; i < 5; i++) {
        M5.Lcd.fillRect(230 + i * (cellSize + 2), ly, cellSize, cellSize, GH_COLORS[i]);
    }
    M5.Lcd.drawString("More", 268, ly);
}

// ============================================================
//  Screen 3: GitHub Streak & Stats
// ============================================================

void drawGHStats() {
    drawHeader("GITHUB STATS");

    if (!gh.valid) {
        M5.Lcd.setTextColor(DIM_COLOR);
        M5.Lcd.drawString("Loading...", 120, 120);
        return;
    }

    M5.Lcd.setFont(&fonts::Font2);
    char buf[48];

    // Current streak
    int y = 50;
    M5.Lcd.setTextColor(DIM_COLOR);
    M5.Lcd.drawString("Current Streak", 40, y);
    M5.Lcd.setFont(&fonts::Font4);
    M5.Lcd.setTextColor(gh.currentStreak > 0 ? ACCENT_COLOR : NEGATIVE_COLOR);
    snprintf(buf, sizeof(buf), "%d days", gh.currentStreak);
    M5.Lcd.drawString(buf, 40, y + 22);

    // Longest streak
    y = 110;
    M5.Lcd.setFont(&fonts::Font2);
    M5.Lcd.setTextColor(DIM_COLOR);
    M5.Lcd.drawString("Longest Streak", 40, y);
    M5.Lcd.setFont(&fonts::Font4);
    M5.Lcd.setTextColor(ACCENT_COLOR);
    snprintf(buf, sizeof(buf), "%d days", gh.longestStreak);
    M5.Lcd.drawString(buf, 40, y + 22);

    // Total contributions
    y = 170;
    M5.Lcd.setFont(&fonts::Font2);
    M5.Lcd.setTextColor(DIM_COLOR);
    M5.Lcd.drawString("Total (Last Year)", 40, y);
    M5.Lcd.setFont(&fonts::Font4);
    M5.Lcd.setTextColor(TEXT_COLOR);
    snprintf(buf, sizeof(buf), "%d", gh.totalContribs);
    M5.Lcd.drawString(buf, 40, y + 22);
}

// ============================================================
//  Screen dispatcher
// ============================================================

void drawCurrentScreen() {
    M5.Lcd.fillScreen(BG_COLOR);
    switch (currentScreen) {
        case 0: drawCFRatingScreen(); break;
        case 1: drawCFRecentScreen(); break;
        case 2: drawGHHeatmap();      break;
        case 3: drawGHStats();        break;
    }
}

// ============================================================
//  Touch handling (swipe left/right)
// ============================================================

void handleTouch() {
    auto t = M5.Touch.getDetail();

    if (t.wasPressed()) {
        touchStartX = t.x;
    }

    if (t.wasReleased() && touchStartX >= 0) {
        int dx = t.x - touchStartX;
        if (dx < -40) {
            // Swipe left → next screen
            currentScreen = (currentScreen + 1) % SCREEN_COUNT;
            lastScreenChange = millis();
            drawCurrentScreen();
        } else if (dx > 40) {
            // Swipe right → prev screen
            currentScreen = (currentScreen - 1 + SCREEN_COUNT) % SCREEN_COUNT;
            lastScreenChange = millis();
            drawCurrentScreen();
        }
        touchStartX = -1;
    }
}

// ============================================================
//  Setup & Loop
// ============================================================

void setup() {
    auto cfg = M5.config();
    M5.begin(cfg);
    M5.Lcd.setRotation(1);
    M5.Lcd.fillScreen(BG_COLOR);
    M5.Lcd.setBrightness(80);

    // Startup splash
    M5.Lcd.setFont(&fonts::Font4);
    M5.Lcd.setTextColor(ACCENT_COLOR);
    M5.Lcd.drawCentreString("CF + GH Tracker", 160, 80, 1);
    M5.Lcd.setFont(&fonts::Font2);
    M5.Lcd.setTextColor(DIM_COLOR);
    M5.Lcd.drawCentreString("Connecting to WiFi...", 160, 120, 1);

    // Connect WiFi
    WiFi.begin(WIFI_SSID, WIFI_PASS);
    int retries = 0;
    while (WiFi.status() != WL_CONNECTED && retries < 30) {
        delay(500);
        retries++;
    }

    if (WiFi.status() == WL_CONNECTED) {
        M5.Lcd.drawCentreString("Fetching data...", 160, 145, 1);
        fetchCFData();
        fetchGHData();
        lastRefresh = millis();
    } else {
        M5.Lcd.setTextColor(NEGATIVE_COLOR);
        M5.Lcd.drawCentreString("WiFi failed!", 160, 145, 1);
        delay(2000);
    }

    lastScreenChange = millis();
    drawCurrentScreen();
}

void loop() {
    M5.update();
    handleTouch();

    // Auto-advance slideshow
    if (millis() - lastScreenChange > SLIDESHOW_INTERVAL) {
        currentScreen = (currentScreen + 1) % SCREEN_COUNT;
        lastScreenChange = millis();
        drawCurrentScreen();
    }

    // Auto-refresh
    if (millis() - lastRefresh > REFRESH_INTERVAL) {
        if (WiFi.status() == WL_CONNECTED) {
            fetchCFData();
            fetchGHData();
            drawCurrentScreen();
        }
        lastRefresh = millis();
    }

    delay(20);
}