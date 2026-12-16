# Component and asset notices

This repository collects several firmware projects and board drawings. Preserve the original file headers, authorship and drawing credits.

- [Iot_Contest-main/LICENSE](../Iot_Contest-main/LICENSE) contains Apache License 2.0. Several P4 files also carry their own SPDX identifiers.
- [csi_posture_detect/idf_component.yml](../Iot_Contest-main/components/csi_posture_detect/idf_component.yml) declares MIT for that component. A compiled ESP-DL model and its graph description are supplied. Training data and training code are absent.
- [Generated UI sources](../Iot_Contest-main/components/uidesign/main_design) and some [custom UI files](../Iot_Contest-main/components/uidesign/custom) retain NXP proprietary notices. Refer to those notices and the applicable GUI Guider terms when reusing generated material.
- The generated [LVGL font tables](../Iot_Contest-main/components/uidesign/main_design/guider_fonts) have SourceHanSerifSC symbol names but their generator comments reference SimHei. Verify the font rights for your intended use or regenerate the tables with a suitable font.
- ESP-IDF and registry dependencies are obtained separately at build time. Their own distribution terms apply.

No single license is asserted here for all firmware, model artifacts, fonts and hardware drawings.
