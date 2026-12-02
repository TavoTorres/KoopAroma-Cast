# KoopAroma Cast — Receptor DLNA Video/Audio y Screen Cast para Wii U (Aroma)

Proyecto generado con **KoopAroma Cast Studio** para **Nintendo Wii U con Aroma (`.wuhb`)**.

## Qué hace al abrir la app en tu Wii U

1. **DLNA activo al instante:** En cuanto abres **KoopAroma Cast** en Aroma, se anuncia automáticamente en tu red Wi-Fi (SSDP `NOTIFY` + `M-SEARCH`) como **Wii U Sala (KoopAroma Cast)**.
2. **IP visible en pantalla:** Muestra `http://<IP-WIIU>:8080` usando la fuente nativa de Wii U (`OSGetSharedData` + `SDL2_ttf`).
3. **Decodificación de Video y Audio:** Incluye **FFmpeg-wiiu** (aceleración H.264 de Wii U `h264_wiiu` + audio AAC/MP3/FLAC por SDL2) para reproducir automáticamente cualquier video o música que envíes desde **BubbleUPnP**, **Web Video Caster**, **HiCast** o **VLC**.
4. **Screen Cast móvil:** Compatible con **Screen Stream over HTTP** y el portal web móvil en `http://<IP-WIIU>:8080/`.

## 1. Compilar el archivo `.wuhb` en GitHub Actions

1. Crea un repositorio en GitHub y sube toda esta carpeta (incluyendo `.github/workflows/build-wuhb.yml`).
2. Abre la pestaña **Actions** en GitHub.
3. Espera a que termine **Compilar KoopAromaCast (.wuhb para Aroma)** (la primera compilación toma ~4-5 min porque compila FFmpeg-wiiu; luego queda guardado en caché y tarda ~30 s).
4. En **Artifacts**, descarga `KoopAromaCast-aroma-wuhb` y extrae `KoopAromaCast.wuhb`.

## 2. Instalar en tu Wii U con Aroma

1. Copia `KoopAromaCast.wuhb` en `sd:/wiiu/apps/KoopAromaCast.wuhb`.
2. Abre **KoopAroma Cast** desde el menú de Wii U.
3. Abre **BubbleUPnP** o **Web Video Caster** en tu Android (mismo Wi-Fi), selecciona **Wii U Sala (KoopAroma Cast)** y envía tu video o canción: empezará a reproducirse automáticamente en tu TV y GamePad.

## 3. Controles en el Wii U GamePad

- **A:** Pausar / Reanudar reproducción
- **B:** Detener y volver a pantalla de espera DLNA
- **Arriba / Abajo (Cruceta):** Subir o bajar volumen
- **X:** Rotar imagen 90°
- **Y:** Mostrar u ocultar barra HUD
- **+ (Plus):** Cambiar relación de aspecto (Ajustar / Rellenar / Original)
- **HOME:** Salir al menú de Aroma de forma segura
