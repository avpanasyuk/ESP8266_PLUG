---
name: one-image-fan-bridge-stays
description: His decision 2026-12-18 - the fan bridge stays in the one fleet image; no branch and no separate fan build
metadata:
  type: project
---

The fan bridge stays compiled into the single fleet `plug.bin`, although only plug-E141A0 uses it. He
raised a fan branch, was offered a second build from the same source, and answered: "no, do not
split, leave as it is now."

**Why:** he gave no reason. The known cost is about 1.5 KB RAM and 13 KB flash per plug, and every
fan release reaches every plug.
**How to apply:** do not propose the split again unless something changes, such as the image nearing
the OTA size limit. Batch fan changes to keep fleet releases few.
Related: [[fleet-deploy-not-espota]], [[request-from-SpinningLED-fan-relay]].
