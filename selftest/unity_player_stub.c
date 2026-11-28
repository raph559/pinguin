// Only for linking unity_launcher.c: a stand-in with the name and symbol of the game's UnityPlayer.so, never shipped.
int _Z10PlayerMainiPPc(int argc, char **argv) {
    (void)argc;
    (void)argv;
    return 1;
}
