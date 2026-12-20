# TT Play engine

The engine that lets **TT Play** (by Top Tutorials) run Windows PC games on Android phones.

This repository only contains build scripts, patches and test programs. GitHub Actions builds every
part from its official source code and publishes the result under **Releases**; the TT Play app
downloads it on first start.

| Part | What it does |
|---|---|
| Wine (Valve Proton, ARM64EC, Android) | Runs Windows programs without Windows |
| FEX (Windows DLLs) | Translates x86 (Intel/AMD) game code to the phone's ARM processor inside Wine |
| Test programs | Small Windows programs that check the engine works on a phone |

Sources, licenses and our changes: see [NOTICE.md](NOTICE.md).

TT Play contains no games. Use only games you own.
