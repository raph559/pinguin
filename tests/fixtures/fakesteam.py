"""The C source of an i386 libsteam_api.so that lets a game run without a Steam client, for tests that start a game's
own launcher (Tomb Raider's, tests/test_native_x86.py). SteamAPI_Init succeeds; each interface accessor returns an
object whose methods return a default and say once which interface and slot was called. The slots that must return a
string, a non-zero value or a CSteamID follow the Steamworks SDK 1.3x orders: SteamUser018, SteamFriends015,
STEAMAPPS_INTERFACE_VERSION007, SteamUtils007."""

INTERFACES = ["Client", "User", "Friends", "Apps", "Utils", "UserStats", "RemoteStorage", "Matchmaking",
              "MatchmakingServers", "Networking", "Screenshots", "HTTP", "UnifiedMessages", "Controller", "UGC", "AppList",
              "Music", "MusicRemote", "HTMLSurface", "Inventory", "Video"]
SLOTS = 128
# (interface, slot): ("int", value) | ("str", text) | ("steamid",)
RETURNS = {
    ("User", 1): ("int", 1),            # BLoggedOn
    ("User", 2): ("steamid",),          # GetSteamID
    ("Friends", 0): ("str", "Player"),  # GetPersonaName
    ("Friends", 2): ("int", 1),         # GetPersonaState: online
    ("Friends", 7): ("str", ""),        # GetFriendPersonaName
    ("Apps", 0): ("int", 1),            # BIsSubscribed
    ("Apps", 4): ("str", "english"),    # GetCurrentGameLanguage
    ("Apps", 5): ("str", "english"),    # GetAvailableGameLanguages
    ("Apps", 6): ("int", 1),            # BIsSubscribedApp
    ("Apps", 20): ("steamid",),         # GetAppOwner
    ("Utils", 2): ("int", 1),           # GetConnectedUniverse: public
    ("Utils", 4): ("str", "US"),        # GetIPCountry
}


def source(app_id):
    lines = ["int dprintf(int, const char *, ...);",
             "static const char *names[] = {" + ", ".join(f'"{n}"' for n in INTERFACES) + "};",
             f"static unsigned char seen[{len(INTERFACES) * SLOTS}];",
             "__attribute__((visibility(\"hidden\"))) int fake_steam_method(int k) {",
             f"    if (!seen[k]) {{ seen[k] = 1; dprintf(2, \"fake steam: %s slot %d\\n\", names[k / {SLOTS}], "
             f"k % {SLOTS}); }}",
             "    switch (k) {"]
    returns = {**RETURNS, ("Utils", 9): ("int", app_id)}  # GetAppID
    for (interface, slot), what in returns.items():
        k = INTERFACES.index(interface) * SLOTS + slot
        if what[0] == "int":
            lines.append(f"    case {k}: return {what[1]};")
        elif what[0] == "str":
            lines.append(f'    case {k}: return (int)"{what[1]}";')
    lines += ["    default: return 0;", "    }", "}", '__asm__(".text\\n"']
    for i, interface in enumerate(INTERFACES):
        for slot in range(SLOTS):
            k = i * SLOTS + slot
            if returns.get((interface, slot), ("",))[0] == "steamid":
                # A CSteamID returned through the hidden pointer, which the callee pops (i386 System V).
                lines.append(f'        "t{k}: pushl ${k}; call fake_steam_method; addl $4, %esp; movl 4(%esp), %eax; '
                             f'movl $1, (%eax); movl $0x01100001, 4(%eax); ret $4\\n"')
            else:
                lines.append(f'        "t{k}: pushl ${k}; call fake_steam_method; addl $4, %esp; xorl %edx, %edx; ret\\n"')
    lines.append(");")
    for i, interface in enumerate(INTERFACES):
        thunks = [f"t{i * SLOTS + s}" for s in range(SLOTS)]
        lines.append("extern void " + ", ".join(f"{t}(void)" for t in thunks) + ";")
        lines.append(f"static void *vt_{interface}[] = {{" + ", ".join(thunks) + "};")
        lines.append(f"static struct {{ void **vt; }} obj_{interface} = {{vt_{interface}}};")
        lines.append(f"void *Steam{interface}(void) {{ return &obj_{interface}; }}")
    lines += [
        "int SteamAPI_Init(void) { dprintf(2, \"fake steam: SteamAPI_Init\\n\"); return 1; }",
        "int SteamAPI_InitSafe(void) { return 1; }",
        "int SteamAPI_IsSteamRunning(void) { return 1; }",
        "int SteamAPI_RestartAppIfNecessary(unsigned id) { (void)id; return 0; }",
        "void SteamAPI_Shutdown(void) {}",
        "void SteamAPI_RunCallbacks(void) {}",
        "void SteamAPI_RegisterCallback(void *c, int n) { (void)c; (void)n; }",
        "void SteamAPI_UnregisterCallback(void *c) { (void)c; }",
        "void SteamAPI_RegisterCallResult(void *c, unsigned long long h) { (void)c; (void)h; }",
        "void SteamAPI_UnregisterCallResult(void *c, unsigned long long h) { (void)c; (void)h; }",
        "void SteamAPI_WriteMiniDump(unsigned a, void *b, unsigned c) { (void)a; (void)b; (void)c; }",
        "void SteamAPI_SetMiniDumpComment(const char *m) { (void)m; }",
        "int SteamAPI_GetHSteamUser(void) { return 1; }",
        "int SteamAPI_GetHSteamPipe(void) { return 1; }",
        "int SteamGameServer_Init(unsigned a, unsigned short b, unsigned short c, unsigned short d, int e, const char *f) "
        "{ (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }",
        "void SteamGameServer_Shutdown(void) {}",
        "void SteamGameServer_RunCallbacks(void) {}",
        "int SteamGameServer_BSecure(void) { return 0; }",
        "unsigned long long SteamGameServer_GetSteamID(void) { return 0; }",
        "void *SteamGameServer(void) { return 0; }",
        "void *SteamGameServerUtils(void) { return 0; }",
        "void *SteamGameServerNetworking(void) { return 0; }",
        "void *SteamGameServerStats(void) { return 0; }",
    ]
    return "\n".join(lines) + "\n"
