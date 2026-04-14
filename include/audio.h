// Módulo de audio: stream de MP3 desde la SD hacia un parlante BT (A2DP source).
//
// Internamente arma la cadena:
//   File (SD) ──> EncodedAudioStream(MP3DecoderHelix) ──> A2DPStream ──> Bluetooth
//
// El "bombeo" lo hace audio::loop(), que debe llamarse en cada iteración del
// loop() principal (es no bloqueante: copia un chunk y vuelve).

#pragma once

#include <Arduino.h>

namespace audio {

// Inicializa el A2DP source. `speakerName` es el nombre Bluetooth del parlante
// destino (case sensitive). Si es nullptr o "", la librería se conecta al
// primer dispositivo A2DP sink que encuentre.
void begin(const char* speakerName);

// Abre el archivo en la SD y arranca la reproducción. Devuelve false si no
// se pudo abrir el archivo (ruta inválida, no existe, SD ocupada, etc.).
bool play(const String& path);

// Detiene la reproducción actual y cierra el archivo.
void stop();

// Bombea datos del decoder hacia el sink A2DP. Llamar cada iteración de loop().
void loop();

// True si hay un archivo abierto reproduciéndose.
bool isPlaying();

// Ruta del archivo en reproducción (vacío si nada).
const String& currentPath();

}  // namespace audio
