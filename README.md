# Video2X Qt6

> [!IMPORTANT]
> Please create issues in the [Video2X repo](https://github.com/k4yt3x/video2x) for centralized issue-tracking.

The Qt6 graphical user interface for [Video2X](https://github.com/k4yt3x/video2x). You can download the releases on Video2X's [releases page](https://github.com/k4yt3x/video2x/releases). Build instructions and usages are available on the [documentation site](https://docs.video2x.org/).

![6.3.0-screenshot](https://github.com/user-attachments/assets/c5442f84-5ffc-4476-915f-a0fc188a2cb3)

## Optional Real-ESRGAN Plus 2× scaling

For a 1920 × 1080 input, select **Filter → Real-ESRGAN → realesrgan-plus → 2×** to target 3840 × 2160. Scaling does not interpolate frames.

The default is 4×. To enable 2×, place a compatible NCNN model pair in `models/realesrgan/` beside the GUI executable or in the current working directory before opening the task dialog. On Linux, the standard Video2X data directories (`/usr/local/share/video2x/` and `/usr/share/video2x/`) and the mounted AppImage data directory are also checked.

- `realesrgan-plus-x2.param`
- `realesrgan-plus-x2.bin`

Use matching 2× weights and network parameters compatible with the Video2X backend. Renaming 4× files or a PyTorch checkpoint will not work. This GUI change does not bundle or download model files. If either file is absent or unreadable, only 4× is listed for Plus.

## Translations

Special thanks to:

- [@reindex-ot](https://github.com/reindex-ot) for providing the Japanese (Japan) translation.
- [@ruiramalhoofc](https://github.com/ruiramalhoofc) for providing the Portuguese (Portugal) translation.
- [@GautDlpr](https://github.com/GautDlpr) for providing the French (France) translation.
- [@Pete4K](https://github.com/Pete4K) for providing the German (Germany) translation.

## License

This project is licensed under the [ISC license](LICENSE).\
Copyright (C) 2024-2025 K4YT3X.
