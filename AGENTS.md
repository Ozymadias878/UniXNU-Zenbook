# Working on this port

- Read [README.md](README.md) and the relevant area of [porting.toml](porting.toml) first. Update that area with every code change.
- Results recorded in the Yoga Slim 7x repository are not results for the A14. Until a boot log from an A14 exists, write `Hardware: NOT RUN`.
- Report host checks, CI and hardware results separately.
- Never write to the internal NVMe, its partitions, or Windows boot entries. Formatting or repartitioning the USB drive needs the owner's explicit yes.
- Keep GPU register access off until the X1-45 clock sequence is written. The inherited sequence is for X1-85.
- Keep signature, volume identity and integrity checks. Do not commit Apple images, vendor firmware or device identifiers.
