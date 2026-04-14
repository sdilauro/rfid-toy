// Implementación del módulo audio: SPIFFS -> MP3 -> A2DP source.
//
// Notas de diseño:
//  - Las canciones viven en SPIFFS (flash interna del ESP32). El layout de
//    particiones está en partitions.csv y le da ~1.375 MB a SPIFFS, que
//    alcanza para 3-5 canciones cortas a 64-128 kbps.
//  - Usamos arduino-audio-tools (Phil Schatzmann) que ya integra A2DPStream
//    encima de ESP32-A2DP. Eso nos evita gestionar el ring buffer a mano.
//  - El decoder Helix decodifica MP3 a PCM 16-bit. Asumimos canciones a
//    44.1 kHz estéreo, que es lo que pide A2DP. Si el MP3 viene a otro
//    sample rate el sink BT puede sonar acelerado/lento; lo dejamos
//    documentado y se puede agregar ResampleStream más adelante si hace falta.
//  - StreamCopy.copy() es no bloqueante: copia hasta DEFAULT_BUFFER_SIZE bytes
//    y vuelve. Llamarlo desde loop() es suficiente para alimentar el buffer
//    interno del A2DP source.

#include "audio.h"

#include <SPIFFS.h>

#include "AudioTools.h"
#include "AudioTools/Communication/A2DPStream.h"
#include "AudioTools/AudioCodecs/CodecMP3Helix.h"

namespace audio {

namespace {

A2DPStream a2dp;
MP3DecoderHelix mp3;
// El decoder escribe PCM al A2DPStream; nosotros le damos bytes MP3 crudos.
EncodedAudioStream decoder(&a2dp, &mp3);

File current_file;
StreamCopy copier(decoder, current_file);

bool g_playing = false;
String g_current_path;

// True solo después de un audio::begin() exitoso. Si begin() nunca se
// llamó (audio "parqueado"), play() y loop() salen temprano sin tocar
// el A2DPStream — tocarlo sin haberlo inicializado bloquea/cuelga el
// loop principal y rompe el polling del RFID.
bool g_initialized = false;

// MAC del parlante BT target. Pre-cargamos esto en la lib como
// "last_connection" antes de a2dp.begin(), así el A2DP source intenta
// CONEXIÓN DIRECTA en lugar de hacer inquiry. La rama de reconnect en
// BluetoothA2DPSource.cpp:533 verifica esto exactamente: si hay una
// last_connection guardada, llama a connect_to(addr) sin discovery.
//
// Esto evita por completo el problema del inquiry no encontrando nada,
// que es el bloqueo actual del proyecto. Cuando consigamos otro parlante
// o cambies de SoundCore, hay que actualizar esta MAC.
//
// SoundCore 2: 08:EB:ED:6C:85:E7
esp_bd_addr_t g_speaker_mac = {0x08, 0xEB, 0xED, 0x6C, 0x85, 0xE7};

// Callback que se dispara por CADA dispositivo BT descubierto durante el
// inquiry, sin filtrar por nombre. Lo usamos en modo debug para ver
// realmente qué está encontrando el ESP32. Devolvemos true para aceptar
// el primer dispositivo que aparezca como sink A2DP — en producción
// querríamos filtrar por nombre acá.
bool ssid_logger(const char* ssid, esp_bd_addr_t address, int rssi) {
    Serial.printf("[BT][discover] '%s' rssi=%d addr=%02x:%02x:%02x:%02x:%02x:%02x\n",
                  ssid ? ssid : "(sin nombre)",
                  rssi,
                  address[0], address[1], address[2],
                  address[3], address[4], address[5]);
    return true;  // aceptamos cualquier cosa
}

}  // namespace

void begin(const char* speakerName) {
    auto cfg = a2dp.defaultConfig(TX_MODE);
    if (speakerName && speakerName[0] != '\0') {
        cfg.name = speakerName;
    }
    // Si no llegan datos, mandamos silencio en vez de cortar la conexión BT.
    cfg.silence_on_nodata = true;
    cfg.auto_reconnect = true;

    // Pre-cargar la MAC del parlante como "last connection". Cuando la
    // lib arranca su state machine, ve que ya tiene una conexión previa
    // guardada y va por la rama de reconnect (connect_to directo) en vez
    // de hacer inquiry. Eso esquiva todo el problema del discovery.
    a2dp.source().set_auto_reconnect(g_speaker_mac);
    Serial.printf("[audio] target MAC: %02x:%02x:%02x:%02x:%02x:%02x\n",
                  g_speaker_mac[0], g_speaker_mac[1], g_speaker_mac[2],
                  g_speaker_mac[3], g_speaker_mac[4], g_speaker_mac[5]);

    // Activar Secure Simple Pairing — método de pairing moderno que la
    // mayoría de los parlantes BT actuales requieren. Sin esto, el primer
    // pairing con un device "nuevo" suele ser rechazado.
    a2dp.source().set_ssp_enabled(true);

    // DEBUG: registrar callback para ver TODO lo que descubra el inquiry,
    // por si por algún motivo cae igual en discovery (debería no pasar).
    a2dp.source().set_ssid_callback(ssid_logger);

    a2dp.begin(cfg);

    // Formato esperado en la salida del decoder. Helix lo ajusta cuando ve
    // los headers reales del MP3, pero damos un default razonable.
    auto dec_cfg = decoder.defaultConfig();
    dec_cfg.sample_rate = 44100;
    dec_cfg.channels = 2;
    dec_cfg.bits_per_sample = 16;
    decoder.begin(dec_cfg);

    g_initialized = true;
    Serial.println("[audio] A2DP source iniciado");
}

bool play(const String& path) {
    // Modo "parqueado": audio::begin() no se llamó. Solo loguear y bailar
    // para no tocar el A2DPStream sin inicializar.
    if (!g_initialized) {
        g_current_path = path;
        Serial.printf("[audio] (parqueado) play: %s\n", path.c_str());
        return true;
    }

    stop();

    current_file = SPIFFS.open(path.c_str(), FILE_READ);
    if (!current_file) {
        Serial.printf("[audio] no se pudo abrir %s\n", path.c_str());
        return false;
    }

    // Reset del decoder por si quedó estado del MP3 anterior.
    mp3.begin();

    g_playing = true;
    g_current_path = path;
    Serial.printf("[audio] play: %s (%u bytes)\n",
                  path.c_str(),
                  (unsigned)current_file.size());
    return true;
}

void stop() {
    if (!g_initialized) {
        if (g_current_path.length() > 0) {
            Serial.println("[audio] (parqueado) stop");
        }
        g_current_path = "";
        return;
    }

    if (current_file) {
        current_file.close();
    }
    if (g_playing) {
        mp3.end();
        Serial.println("[audio] stop");
    }
    g_playing = false;
    g_current_path = "";
}

void loop() {
    // En modo parqueado no hay nada que bombear.
    if (!g_initialized) return;
    if (!g_playing) return;

    size_t copied = copier.copy();

    // Fin del archivo: copy() devolvió 0 y ya no hay bytes pendientes.
    if (copied == 0 && !current_file.available()) {
        Serial.println("[audio] fin de pista");
        stop();
    }
}

bool isPlaying() {
    // En parqueado consideramos "playing" si hay un current_path activo,
    // así la UI sigue mostrando qué tarjeta tendría que estar sonando.
    if (!g_initialized) return g_current_path.length() > 0;
    return g_playing;
}

const String& currentPath() {
    return g_current_path;
}

}  // namespace audio
