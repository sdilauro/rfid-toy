# RFID Music Toy

Juguete basado en ESP32 que detecta tarjetas/llaveros RFID y reproduce una canción
asociada a cada uno por Bluetooth (A2DP source) hacia un parlante o auricular.
Las canciones se guardan como MP3 en la **flash interna del ESP32** (SPIFFS)
y se administran desde un pequeño servidor web embebido en el propio ESP32.

## Componentes

| Bloque       | Hardware                                  |
|--------------|-------------------------------------------|
| MCU          | ESP32 (cualquier DevKit, 4 MB de flash)   |
| RFID         | RC522 (13.56 MHz, SPI)                    |
| Almacenaje   | SPIFFS en la flash interna del ESP32      |
| Audio        | Bluetooth A2DP source (parlante/auricular)|
| Alimentación | 5V (USB) / batería LiPo opcional          |

## Cableado tentativo (ESP32 DevKit v1)

| Señal        | ESP32 | RC522 |
|--------------|-------|-------|
| 3V3          | 3V3   | 3.3V  |
| GND          | GND   | GND   |
| SCK (VSPI)   | 18    | SCK   |
| MISO (VSPI)  | 19    | MISO  |
| MOSI (VSPI)  | 23    | MOSI  |
| CS RC522     | 5     | SDA   |
| RST RC522    | 22    | RST   |

> El audio A2DP no usa pines físicos: el ESP32 envía PCM por Bluetooth.

## Software

- Framework: **PlatformIO** + Arduino-ESP32
- Librerías clave:
  - `miguelbalboa/MFRC522` — lectura RC522
  - `pschatzmann/ESP32-A2DP` — A2DP source
  - `pschatzmann/arduino-audio-tools` — decodificación MP3 a PCM
  - `me-no-dev/ESPAsyncWebServer` + `AsyncTCP` — servidor web con upload
  - `bblanchon/ArduinoJson` — mapeo UID → archivo

## Almacenamiento (SPIFFS)

Todo vive en la flash interna del ESP32, en una partición SPIFFS de
**~1.375 MB** definida en `partitions.csv`. Eso alcanza para la UI web
(`index.html`), `mappings.json` y unas pocas canciones MP3 cortas a
64-128 kbps. El layout es single-app (sin OTA) para maximizar el espacio
disponible para canciones.

Hay dos formas de meter canciones en el dispositivo:

1. **Desde la UI web** (`POST /api/upload`): rápido, no requiere reflashear.
   Persiste entre boots.
2. **Pre-empaquetadas en `data/songs/`**: cualquier `.mp3` ahí se sube junto
   con `index.html` cuando se ejecuta `pio run -t uploadfs`.

> ⚠️ **Cuidado**: `pio run -t uploadfs` borra todo SPIFFS y lo reescribe con
> el contenido de `data/`. Las canciones subidas por la web se pierden si
> no están también en `data/songs/`.

## Funcionalidad

1. **Boot:** El ESP32 inicia WiFi en modo AP+STA, monta SPIFFS y carga
   `/mappings.json` (UID RFID → ruta del MP3).
2. **Detección:** Se chequea constantemente el RC522. Cuando aparece una tarjeta:
   - Se calcula el UID en hex.
   - Si está mapeado, se abre el MP3 desde SPIFFS y se inicia el stream A2DP.
   - Si no está mapeado, se guarda el UID como "último visto" para que el
     servidor web pueda asignarle un archivo.
3. **Servidor web:** Permite subir nuevos MP3, listar los existentes, ver el
   último UID detectado y crear/editar la asociación UID ↔ archivo.

## Estructura del repo

```
rfid-music-toy/
├── platformio.ini      # Configuración de build / particiones / libs
├── partitions.csv      # Tabla de particiones single-app + SPIFFS grande
├── src/
│   ├── main.cpp        # Entrypoint: RFID, WiFi, web server
│   └── audio.cpp       # Cadena SPIFFS -> MP3 -> A2DP
├── include/
│   └── audio.h         # API del módulo audio
├── data/               # Contenido inicial de SPIFFS (uploadfs)
│   ├── index.html      # UI web
│   └── songs/          # (opcional) MP3s pre-empaquetados
├── lib/                # Librerías locales (vacío por ahora)
└── docs/
    └── mappings.example.json
```

## Próximos pasos

- [x] Bucle de polling del RC522 con anti-rebote y detección de "tarjeta
      retirada" (auto-stop del audio).
- [~] Integrar `arduino-audio-tools` para enviar MP3 → A2DP (módulo `audio`).
      **PARQUEADO**: la lib ESP32-A2DP en modo source tiene problemas de
      compatibilidad con la versión actual de Arduino-ESP32. El inquiry no
      encuentra dispositivos BT clásicos y la conexión directa por MAC
      devuelve `ESP_ERR_INVALID_STATE`. Plan: migrar a I2S DAC (MAX98357A)
      que es más confiable y no compite con WiFi por la radio.
- [ ] **Migrar audio a I2S + DAC MAX98357A**. Comprar el módulo (~3 USD),
      cablear 5 hilos al ESP32 (VIN, GND, BCLK=27, LRC=26, DIN=25 son los
      pines típicos), y cambiar `A2DPStream` por `I2SStream` en `audio.cpp`.
- [x] Endpoint `DELETE /api/mappings?uid=...` y botón en la UI.
- [x] Persistir `mappings.json` en flash (SPIFFS).
- [x] UI web mínima (lista, upload, asignación, estado de reproducción).
- [x] Modo "aprender tarjeta" desde la UI (con feedback sonoro: la canción
      asignada suena al confirmar). Falta el feedback luminoso (LED).
- [ ] WiFi STA configurable desde la web.
- [ ] Pantalla OLED 0.49" I2C (SSD1306, 64x32) para mostrar estado: nombre
      de la canción en curso, último UID, IP del AP, etc. Va por I2C; ojo
      que el SCL por defecto (GPIO 22) hoy lo usa el RST del RC522, hay
      que reasignar uno de los dos al integrarla.
- [ ] (Opcional) Soporte de tarjeta SD si en el futuro se quieren más
      canciones de las que entran en SPIFFS (~1.375 MB).

## Configuración del parlante Bluetooth

El nombre del parlante destino se define en `src/main.cpp` como
`BT_SPEAKER_NAME`. Hay que cambiarlo para que coincida exactamente con el
nombre Bluetooth del parlante / auricular. Si se deja vacío, el firmware se
conecta al primer A2DP sink que detecte.

> Nota: la cadena de audio asume MP3 estéreo a 44.1 kHz (lo más común).
> Si una canción suena acelerada o lenta, probablemente esté a otro sample
> rate y haga falta agregar un `ResampleStream` en `src/audio.cpp`.
