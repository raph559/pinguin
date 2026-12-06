# Roadmap

Engine work planned next. What's already done is in [CHANGELOG.md](../CHANGELOG.md).

- Run a Windows game through Proton on a phone.
- Run a game that needs OpenGL 3.2 or later.
- Wayland surfaces in the guest Vulkan library's window system (`vk/guest_wsi.c`), which only handles X11 so far.
- End-of-file on `AF_UNIX` `SOCK_SEQPACKET` sockets. Darwin has no such socket, and the datagram socket standing in for it (`core/sys_net.c`) reports nothing when the other end closes. Rust waits for that end-of-file, so a Rust program can't start another one.
- Let FEX start `FEXServer` itself. FEX does it with a fork that never calls `exec`, which Pinguin can't run, so the embedding app starts `FEXServer` first (`ios/Engine/PinguinEngine.m`).
- Translate on several threads at once. One thread translates at a time; lookups of translated code already run without the lock.
