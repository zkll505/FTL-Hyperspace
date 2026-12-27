// Streamer Mod: the two things stock Hyperspace Lua can't do.
//   Streamer.sync(url, token, body) -> true if sent, false if the last request is still in flight.
//                                      POSTs body to the Streamer Mod server on a worker thread.
//   Streamer.result()               -> status, body once a request has finished (nothing while pending).
//                                      status < 0 means a network error.
//   Streamer.force_jump(index)      -> jump to starMap.locations[index] next frame, linked or not.
//   Streamer.move_quest(from, to)   -> move the quest at locations[from] onto locations[to] (events swap),
//                                      updating StarMap::addedQuests so the move survives save + reload.
// Only one server per session, and only its /api/sync endpoint: other mods can't use this to reach elsewhere.
#include "Global.h"
#include "CrewMember_Extend.h"
#include "luaInclude.h"
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#endif

namespace
{
std::mutex mtx;
bool busy = false, ready = false;
int status = 0;
std::string response, lockedUrl;
const size_t MAX_RESPONSE = 1 << 20;

#ifdef _WIN32
std::wstring widen(const std::string &s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

int post(const std::string &url, const std::string &token, const std::string &body, std::string &out)
{
    std::wstring wurl = widen(url);
    wchar_t host[256], path[2048];
    URL_COMPONENTS u = {};
    u.dwStructSize = sizeof(u);
    u.lpszHostName = host; u.dwHostNameLength = 256;
    u.lpszUrlPath = path; u.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &u)) return -1;

    HINTERNET s = WinHttpOpen(L"StreamerMod/1", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) return -2;
    WinHttpSetTimeouts(s, 5000, 5000, 5000, 5000);
    int code = -3;
    HINTERNET c = WinHttpConnect(s, host, u.nPort, 0);
    HINTERNET r = c ? WinHttpOpenRequest(c, L"POST", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                         u.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0) : nullptr;
    std::wstring headers = L"Content-Type: application/json\r\nAuthorization: Bearer " + widen(token) + L"\r\n";
    if (r && WinHttpSendRequest(r, headers.c_str(), (DWORD)-1L, (LPVOID)body.data(), (DWORD)body.size(), (DWORD)body.size(), 0)
          && WinHttpReceiveResponse(r, nullptr))
    {
        DWORD st = 0, len = sizeof(st);
        WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &st, &len, WINHTTP_NO_HEADER_INDEX);
        code = (int)st;
        DWORD avail = 0;
        while (WinHttpQueryDataAvailable(r, &avail) && avail > 0 && out.size() < MAX_RESPONSE)
        {
            std::string chunk(avail, '\0');
            DWORD got = 0;
            if (!WinHttpReadData(r, &chunk[0], avail, &got) || got == 0) break;
            out.append(chunk, 0, got);
        }
    }
    if (r) WinHttpCloseHandle(r);
    if (c) WinHttpCloseHandle(c);
    WinHttpCloseHandle(s);
    return code;
}
#else
// ponytail: Windows only (that's the build streamers use); other platforms just report a network error
int post(const std::string &, const std::string &, const std::string &, std::string &) { return -100; }
#endif

bool endsWith(const std::string &s, const char *tail)
{
    size_t n = strlen(tail);
    return s.size() >= n && s.compare(s.size() - n, n, tail) == 0;
}

int l_sync(lua_State *L)
{
    std::string url = luaL_checkstring(L, 1), token = luaL_checkstring(L, 2);
    size_t n;
    const char *b = luaL_checklstring(L, 3, &n);
    bool allowed, started = false;
    {
        // no luaL_error while holding the lock: it longjmps past the unlock
        std::lock_guard<std::mutex> g(mtx);
        if (lockedUrl.empty() && endsWith(url, "/api/sync")) lockedUrl = url;
        allowed = url == lockedUrl;
        if (allowed && !busy)
        {
            busy = true;
            ready = false;
            started = true;
        }
    }
    if (!allowed) return luaL_error(L, "Streamer.sync: only one Streamer Mod server per session, URL must end in /api/sync");
    if (started)
    {
        std::thread([url, token, body = std::string(b, n)] {
            std::string out;
            int code = post(url, token, body, out);
            std::lock_guard<std::mutex> g(mtx);
            status = code;
            response.swap(out);
            busy = false;
            ready = true;
        }).detach();
    }
    lua_pushboolean(L, started);
    return 1;
}

int l_result(lua_State *L)
{
    std::lock_guard<std::mutex> g(mtx);
    if (!ready) return 0;
    ready = false;
    lua_pushinteger(L, status);
    lua_pushlstring(L, response.data(), response.size());
    return 2;
}

int l_force_jump(lua_State *L)
{
    lua_Integer i = luaL_checkinteger(L, 1);
    WorldManager *w = G_->GetWorld();
    bool ok = w && w->bStartedGame && w->commandGui && i >= 0 && i < (lua_Integer)w->starMap.locations.size();
    if (ok)
    {
        // same steps Hyperspace uses to force the boss jump (CustomEvents.cpp)
        StarMap &m = w->starMap;
        m.potentialLoc = m.locations[i];
        m.readyToTravel = true;
        m.outOfFuel = false;
        w->commandGui->waitLocation = false;
    }
    lua_pushboolean(L, ok);
    return 1;
}

int l_move_quest(lua_State *L)
{
    lua_Integer from = luaL_checkinteger(L, 1), to = luaL_checkinteger(L, 2);
    WorldManager *w = G_->GetWorld();
    StarMap *m = w && w->bStartedGame ? &w->starMap : nullptr;
    lua_Integer n = m ? (lua_Integer)m->locations.size() : 0;
    bool ok = m && from >= 0 && from < n && to >= 0 && to < n && from != to;
    if (ok)
    {
        Location *a = m->locations[from], *b = m->locations[to];
        ok = a->questLoc && !b->questLoc && b->visited == 0 && b != m->currentLoc;
        if (ok)
        {
            std::swap(a->event, b->event);
            a->questLoc = false;
            b->questLoc = true;
            // Hyperspace's SaveGame drops addedQuests entries whose beacon lost its quest marker
            for (auto &q : m->addedQuests)
                if (q.second == (int)from) q.second = (int)to;
        }
    }
    lua_pushboolean(L, ok);
    return 1;
}

// rebuild the power bar after a system is installed mid-run (same call Hyperspace makes when it removes one)
int l_refresh_systems(lua_State *L)
{
    WorldManager *w = G_->GetWorld();
    bool ok = w && w->bStartedGame && w->commandGui;
    if (ok) w->commandGui->sysControl.CreateSystemBoxes();
    lua_pushboolean(L, ok);
    return 1;
}

// show the event at the player's beacon now, no jump: Lua puts a custom event there first (same call Hyperspace's LoadEvent makes)
int l_run_current(lua_State *L)
{
    WorldManager *w = G_->GetWorld();
    bool ok = w && w->bStartedGame && w->commandGui && w->starMap.currentLoc && w->starMap.currentLoc->event;
    if (ok) w->UpdateLocation(w->starMap.currentLoc->event);
    lua_pushboolean(L, ok);
    return 1;
}

// weather at the player's beacon now: the call FTL makes when an event changes the environment (0 none .. 6 PDS; target 0 = PDS fires at the player)
int l_set_weather(lua_State *L)
{
    lua_Integer env = luaL_checkinteger(L, 1), target = luaL_optinteger(L, 2, 0);
    WorldManager *w = G_->GetWorld();
    bool ok = w && w->bStartedGame && env >= 0 && env <= 6;
    if (ok)
    {
        // ModifyEnvironment only adds a hazard, so clear the old one first (as Hyperspace's removeHazards does)
        SpaceManager &s = w->space;
        s.asteroidGenerator.bRunning = false;
        s.SetPulsarLevel(false);
        s.SetPlanetaryDefense(false, 0);
        s.SetFireLevel(false);
        s.nebulaClouds.clear();
        s.bStorm = false;
        s.bNebula = false;
        if (env) w->ModifyEnvironment((int)env, (int)target);
    }
    lua_pushboolean(L, ok);
    return 1;
}

// how far the rebel fleet moves on the next jump (0 while a fleet delay is running)
int l_fleet_step(lua_State *L)
{
    WorldManager *w = G_->GetWorld();
    lua_pushinteger(L, w && w->bStartedGame ? w->starMap.GetNextDangerMove() : 0);
    return 1;
}

// change one player crew member's race (index into the ship's vCrewList), the way Hyperspace's transformRace power does
int l_set_race(lua_State *L)
{
    lua_Integer i = luaL_checkinteger(L, 1);
    std::string race = luaL_checkstring(L, 2);
    WorldManager *w = G_->GetWorld();
    ShipManager *p = w && w->bStartedGame && w->playerShip ? w->playerShip->shipManager : nullptr;
    bool ok = p && i >= 0 && i < (lua_Integer)p->vCrewList.size();
    if (ok)
    {
        CrewMember_Extend *ex = CM_EX(p->vCrewList[i]);
        ex->originalRace = race;
        ok = ex->TransformRace(race);
    }
    lua_pushboolean(L, ok);
    return 1;
}
}

void streamermod_lua_register(lua_State *L)
{
    static const luaL_Reg fns[] = {
        {"sync", l_sync},
        {"result", l_result},
        {"force_jump", l_force_jump},
        {"move_quest", l_move_quest},
        {"refresh_systems", l_refresh_systems},
        {"run_current", l_run_current},
        {"set_weather", l_set_weather},
        {"set_race", l_set_race},
        {"fleet_step", l_fleet_step},
        {nullptr, nullptr},
    };
    luaL_newlib(L, fns);
    lua_setglobal(L, "Streamer");
}
