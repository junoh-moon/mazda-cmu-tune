# Notices

Everything in this repository is under the MIT License in [LICENSE](LICENSE),
except the files below.

| Path | Terms |
|---|---|
| `vm/qemu-7.2.22-cmu-gpio-readback.patch` | GPL-2.0-or-later. It modifies QEMU, so it keeps QEMU's license. |
| `aa-dr/packaging/usb-entry/js/run.js` and the MP3 title format in `aa-dr/packaging/usb-entry/` | Taken from [Bijan-A/oem-aa-mod-installer](https://github.com/Bijan-A/oem-aa-mod-installer). That repository has no license file, so this repository does not relicense these files. See [aa-dr/packaging/usb-entry/NOTICE.md](aa-dr/packaging/usb-entry/NOTICE.md). |
| `third_party/touchtune/` in the release ZIP (TouchTune 1.2.1, fetched at build time, not in Git) | GPL-3.0-or-later, © its authors; source https://github.com/Miatafy/TouchTune. Its LICENSE, NOTICE and SOURCE.txt are in that folder. |
| `third_party/oem-aa-mod/` in the release ZIP (oem-aa-mod 0.10.0 libraries and resources, fetched at build time, not in Git) | AGPL-3.0, © its authors; source https://github.com/VitaliyKurokhtin/oem-aa-mod/tree/0.10.0. The license text and SOURCE.txt are in that folder. |
| OSM tunnel database (`tunnels-v1.bin`), only on the `aa-dr-candidates` branch | Not part of v1.1.0: the bundled AA DR 1.0.6 ships no map data. Where it is built (that branch's `aa-dr/tools/osm_tunnels.py`), it is © OpenStreetMap contributors under the Open Database License 1.0, with the notice in that branch's `aa-dr/packaging/MAP_DATA_NOTICE.md`. |

Mazda, Mazda Connect and MX-5 are trademarks of their owners. This project is
not affiliated with Mazda, Johnson Controls or any other company.

No Mazda firmware files are stored in Git. Some recipes quote short anchor
lines of Mazda/JCI files so the car can edit its own copies.
