import os

# Embeds assets/Entry.mp3 into src/renderer/entry_audio.hpp as a byte array so the module
# can play the injection sound without shipping a loose file. Run from anywhere:
#   python tools/generate_entry_audio.py
here = os.path.dirname(os.path.abspath(__file__))
src = os.path.join(here, "..", "assets", "Entry.mp3")
out = os.path.join(here, "..", "src", "renderer", "entry_audio.hpp")

data = open(src, "rb").read()
lines = [
    "#pragma once",
    "",
    "// Generated from assets/Entry.mp3 by tools/generate_entry_audio.py. Do not edit by hand.",
    "// clang-format off",
    f"inline constexpr unsigned long kEntryMp3Size = {len(data)};",
    "inline const unsigned char kEntryMp3[] = {",
]
for i in range(0, len(data), 32):
    lines.append("    " + ",".join(f"0x{b:02X}" for b in data[i:i + 32]) + ",")
lines += ["};", "// clang-format on"]
with open(out, "w", encoding="utf-8", newline="\n") as f:
    f.write("\n".join(lines) + "\n")
print("wrote", out, len(data), "bytes")
