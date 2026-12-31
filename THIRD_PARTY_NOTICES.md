# Third-Party Notices

HoverDict is licensed under the [MIT License](LICENSE). This document provides license notices and attributions for third-party code bundled in this repository as well as optional runtimes, open AI models, and dictionaries that HoverDict can download on demand.

---

## 1. Bundled in Source Repository

### miniz (`third_party/miniz`)

- **Author**: Rich Geldreich (`<richgel99@gmail.com>`) and contributors
- **License**: Public Domain / The Unlicense
- **Usage**: Deflate/inflate compression and decompression for offline dictionary formats (`.hdict`, StarDict `.dz`, and `.mdx`).

```text
This is free and unencumbered software released into the public domain.

Anyone is free to copy, modify, publish, use, compile, sell, or
distribute this software, either in source code form or as a compiled
binary, for any purpose, commercial or non-commercial, and by any
means.

In jurisdictions that recognize copyright laws, the author or authors
of this software dedicate any and all copyright interest in the
software to the public domain. We make this dedication for the benefit
of the public at large and to the detriment of our heirs and
successors. We intend this dedication to be an overt act of
relinquishment in perpetuity of all present and future rights to this
software under copyright law.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
IN NO EVENT SHALL THE AUTHORS BE LIABLE FOR ANY CLAIM, DAMAGES OR
OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
OTHER DEALINGS IN THE SOFTWARE.

For more information, please refer to <http://unlicense.org/>
```

### CToon (`third_party/ctoon`)

- **Author**: Mohammad Raziei
- **License**: MIT License
- **Usage**: Fast C99 Token-Oriented Object Notation (TOON) serialization and fault-tolerant LLM/SSE response parsing across AI lookup, bilingual alignment, and Live Caption.

```text
MIT License

Copyright (c) 2025-2026 Mohammad Raziei

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

---

## 2. Optional On-Demand Runtimes, Models & Dictionaries (Not Bundled in Source)

The following components are **not** included in the HoverDict source tree or default portable builds. They are downloaded directly from their upstream hosts only when explicitly selected by the user in Settings or Onboarding, and remain governed by their respective upstream licenses:

### Local AI Inference Runtime

- **`llama.cpp` (`llama-server` / `ggml`)** — Copyright (c) Georgi Gerganov and `llama.cpp` contributors. Distributed under the **MIT License** (<https://github.com/ggml-org/llama.cpp>).

### Open GGUF Models (Downloaded on Demand from Hugging Face)

- **Qwen Family (`Qwen3-VL`, `Qwen3.5`, `Qwen3`, `Qwen3-ASR`)** — Developed by Alibaba Cloud Qwen Team; quantized GGUF packages provided by Qwen, `ggml-org`, and `unsloth`. Licensed under the **Apache License 2.0** (or the model card's specified Qwen license on Hugging Face).
- **Hunyuan-MT (`Hy-MT3`)** — Developed by Tencent Hunyuan Team. Governed by the upstream license specified on the official `tencent/Hy-MT3-*` Hugging Face model cards.
- **Gemma Family (`Gemma 4`)** — Developed by Google. Governed by the **Gemma Terms of Use** / upstream model license on Hugging Face.
- **Neural TTS Models (`Kokoro-82M`, `LFM3-Audio`, `tiny-voca`)** — `Kokoro-82M` by hexgrad (**Apache License 2.0**), `LFM3-Audio` by Liquid AI (upstream Liquid AI model license), and `tiny-voca` (`ggml-org` GGUF distribution under its upstream open license).

### Open Offline Dictionaries (Downloaded on Demand)

- **ECDICT** — Copyright (c) `skywind3000` (Linwei). Distributed under the **MIT License** (<https://github.com/skywind3000/ECDICT>).
- **CC-CEDICT** — Maintained by MDBG and community contributors. Distributed under the **Creative Commons Attribution-ShareAlike 4.0 International License (CC BY-SA 4.0)** (<https://www.mdbg.net/chinese/dictionary?page=cc-cedict>).
- **FreeDict Bilingual Dictionaries** — Maintained by the FreeDict project and contributors (<https://freedict.org/>). Individual dictionary packages are distributed under their respective open-source licenses (such as GPL, LGPL, CC BY-SA, or Freedict upstream terms) as documented in each archive.
