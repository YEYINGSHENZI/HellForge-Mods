# Eagle Auto Rearm

[简体中文](README.md) · English

Import the v1.1.5-hf05.4-client-only ZIP in HellForge and enable it under **CLIENT ONLY**. This package targets Windows x64 and game build **25480438**.

Using an Eagle starts a countdown of 55 seconds by default. When it expires, each Eagle stratagem missing uses gains one charge. Once all Eagle stratagems are empty, the game handles the full rearm.

The mod creates `EagleAutoRearm.cfg` on first run. Set `enabled`, `rearm_seconds`, `rearm_ratio`, `dive_seconds`, or `hud_text` in that file. The HUD countdown uses Simplified Chinese. The compatible four-slot paging mod lets it see Eagle stratagems on hidden pages.
