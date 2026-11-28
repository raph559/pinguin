// A position-independent version of the launcher Unity gives its Linux games. A game's own <name>.x86_64 only calls
// PlayerMain in UnityPlayer.so, but older ones are linked to load at 0x200000, which iOS cannot provide. Built against
// unity_player_stub.c; at run time it loads the game's UnityPlayer.so from its own directory.
int _Z10PlayerMainiPPc(int argc, char **argv);  // PlayerMain(int, char**)

int main(int argc, char **argv) {
    return _Z10PlayerMainiPPc(argc, argv);
}
