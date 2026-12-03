## Notes

Copy the contents of your own decrypted US PS Vita game folder
(`PCSE00899`, v01.00) into `ports/odinsphere/gamedata/`. Launch **Odin
Sphere Leifthrasir** from Ports. Saves are stored in `ports/odinsphere/save/`.
R36S performance tuning is ongoing.

After the first clean exit, the port may spend up to two minutes building
a texture cache for later launches. Delete `ports/odinsphere/texturecache/`
to rebuild it, or set `DCRT_ETC2_AUTO=0` in the launcher environment to
disable automatic texture caching.

Thanks to Vanillaware and Atlus for the game, and AeolusUX for OSRT and
the dcrt components it builds on. [Runtime source and build instructions](https://github.com/AeolusUX/odinsphere-r36s)

## Controls

| Control | Action |
| --- | --- |
| D-pad or left stick | Move or navigate |
| Right face button | Vita Circle |
| Bottom face button | Vita Cross |
| Select + Start | Quit |
