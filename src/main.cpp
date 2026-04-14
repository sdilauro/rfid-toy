// RFID Music Toy — entrypoint del firmware
//
// Hardware: ESP32 + RC522 (SPI) + A2DP source (BT)
// Almacenamiento: SPIFFS en la flash interna (canciones bajo /songs/).
//
// Este archivo coordina los bloques principales (RFID, WiFi, web server,
// audio). La lógica concreta de audio vive en el módulo `audio` para
// mantener este archivo legible.

#include <Arduino.h>
#include <SPI.h>
#include <SPIFFS.h>
#include <WiFi.h>
#include <ArduinoJson.h>
#include <MFRC522.h>
#include <ESPAsyncWebServer.h>

#include "audio.h"

// ---------------------------------------------------------------- Pines ---
// Solo el RC522 ocupa SPI ahora; las canciones viven en SPIFFS (flash interna).
constexpr uint8_t PIN_RC522_SS  = 5;
constexpr uint8_t PIN_RC522_RST = 22;

// ---------------------------------------------------------- WiFi / Web ---
constexpr const char* AP_SSID     = "RFID-Music-Toy";
constexpr const char* AP_PASSWORD = "cambiame123";

// ----------------------------------------------------------- Bluetooth ---
// Nombre del parlante / auricular Bluetooth destino. Cambiarlo para que
// coincida con el dispositivo real (case sensitive). Si se deja vacío,
// la librería se conecta al primer A2DP sink que detecte (más permisivo,
// útil para debug cuando no estás 100% seguro del nombre).
constexpr const char* BT_SPEAKER_NAME = "";

// ----------------------------------------------------------- RFID timing ---
// Cada cuánto se interroga al RC522. 100 ms ≈ 10 Hz, balance razonable
// entre latencia de detección y CPU/SPI libre para el bombeo de audio.
constexpr uint32_t RFID_POLL_INTERVAL_MS = 100;
// Cuántas lecturas vacías consecutivas hacen falta para considerar que la
// tarjeta fue retirada. 3 * 100 ms = 300 ms de tolerancia a parpadeos.
constexpr int RFID_ABSENT_THRESHOLD = 3;

AsyncWebServer server(80);

// ----------------------------------------------------------------- RFID ---
MFRC522 rfid(PIN_RC522_SS, PIN_RC522_RST);

// Último UID detectado, expuesto por el endpoint GET /api/last-uid para
// poder asignarlo desde la UI sin tener que tipearlo a mano.
String g_last_uid = "";
String g_current_uid = "";

// --------------------------------------------------------- Modo aprender ---
// Cuando g_learn_armed == true, la próxima tarjeta detectada se asigna
// automáticamente al archivo en g_learn_target (en vez de reproducir lo que
// ya tuviera asignado). Después se desarma solo. Lo usamos como atajo para
// evitar tipear UIDs a mano en la UI.
//
// Concurrencia: el web handler corre en la task de AsyncTCP, pollRfid corre
// en loopTask. Para arrancar el aprendizaje seteamos PRIMERO el target y
// DESPUÉS el flag, así loopTask nunca lee g_learn_target mientras se está
// modificando. Para cancelar, basta con bajar el flag.
volatile bool g_learn_armed = false;
String g_learn_target = "";

// --------------------------------------------------------- Mapeo UID->mp3 ---
// Estructura en SPIFFS: /mappings.json -> { "AABBCCDD": "/songs/cancion.mp3" }
constexpr const char* MAPPINGS_PATH = "/mappings.json";
JsonDocument g_mappings;

static bool loadMappings() {
    if (!SPIFFS.exists(MAPPINGS_PATH)) {
        g_mappings.to<JsonObject>();
        return true;
    }
    File f = SPIFFS.open(MAPPINGS_PATH, FILE_READ);
    if (!f) return false;
    DeserializationError err = deserializeJson(g_mappings, f);
    f.close();
    if (err) {
        Serial.printf("[mappings] parse error: %s\n", err.c_str());
        g_mappings.to<JsonObject>();
        return false;
    }
    return true;
}

static bool saveMappings() {
    File f = SPIFFS.open(MAPPINGS_PATH, FILE_WRITE);
    if (!f) return false;
    serializeJson(g_mappings, f);
    f.close();
    return true;
}

static String uidToHex(const MFRC522::Uid& uid) {
    String s;
    s.reserve(uid.size * 2);
    for (byte i = 0; i < uid.size; i++) {
        if (uid.uidByte[i] < 0x10) s += '0';
        s += String(uid.uidByte[i], HEX);
    }
    s.toUpperCase();
    return s;
}

// La lógica de audio vive en src/audio.cpp (módulo `audio`). Acá solo la usamos.

// ----------------------------------------------------------------- Web API ---
static void setupWebServer() {
    // UI
    server.on("/", HTTP_GET, [](AsyncWebServerRequest* req) {
        req->send(SPIFFS, "/index.html", "text/html");
    });

    // Último UID escaneado (para asignarlo desde la UI) + estado de audio
    // + estado del modo aprender.
    server.on("/api/last-uid", HTTP_GET, [](AsyncWebServerRequest* req) {
        JsonDocument doc;
        doc["uid"] = g_last_uid;
        doc["current"] = g_current_uid;
        doc["playing"] = audio::isPlaying();
        doc["track"] = audio::currentPath();
        doc["learning"] = g_learn_armed;
        if (g_learn_armed) doc["learnTarget"] = g_learn_target;
        String out;
        serializeJson(doc, out);
        req->send(200, "application/json", out);
    });

    // Listar canciones disponibles en SPIFFS. Como SPIFFS no tiene
    // directorios reales y arduino-esp32 v3.x cambió lo que devuelve
    // f.name() (a veces basename, a veces path completo, depende), lo
    // más robusto es iterar todos los archivos del FS y filtrar por
    // extensión .mp3, y devolver solo el basename sin importar qué
    // prefijo de directorio venga. La UI siempre antepone "/songs/".
    server.on("/api/songs", HTTP_GET, [](AsyncWebServerRequest* req) {
        JsonDocument doc;
        JsonArray arr = doc.to<JsonArray>();
        File root = SPIFFS.open("/");
        if (root) {
            for (File f = root.openNextFile(); f; f = root.openNextFile()) {
                String name = f.name();
                if (!f.isDirectory() && name.endsWith(".mp3")) {
                    // Stripear cualquier prefijo de directorio que venga.
                    int slash = name.lastIndexOf('/');
                    if (slash >= 0) name = name.substring(slash + 1);
                    arr.add(name);
                }
                f.close();
            }
        }
        String out;
        serializeJson(doc, out);
        req->send(200, "application/json", out);
    });

    // Mapeos completos
    server.on("/api/mappings", HTTP_GET, [](AsyncWebServerRequest* req) {
        String out;
        serializeJson(g_mappings, out);
        req->send(200, "application/json", out);
    });

    // Crear/actualizar mapeo: POST /api/mappings  body: {"uid":"...","file":"/songs/x.mp3"}
    server.on("/api/mappings", HTTP_POST,
        [](AsyncWebServerRequest* req) {},
        nullptr,
        [](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            JsonDocument body;
            if (deserializeJson(body, data, len)) {
                req->send(400, "application/json", "{\"error\":\"bad json\"}");
                return;
            }
            // Importante: copiamos a String. Si guardáramos los const char*
            // que devuelve body[...], ArduinoJson v7 los almacena por
            // puntero (no copia), y al volver del handler el body se
            // libera y g_mappings queda con punteros colgando.
            String uid  = body["uid"]  | "";
            String file = body["file"] | "";
            if (uid.length() == 0 || file.length() == 0) {
                req->send(400, "application/json", "{\"error\":\"missing fields\"}");
                return;
            }
            g_mappings[uid] = file;
            saveMappings();
            req->send(200, "application/json", "{\"ok\":true}");
        });

    // Armar el modo aprender: POST /api/learn  body: {"file":"/songs/x.mp3"}
    // La próxima tarjeta detectada quedará asignada a ese archivo.
    server.on("/api/learn", HTTP_POST,
        [](AsyncWebServerRequest* req) {},
        nullptr,
        [](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            JsonDocument body;
            if (deserializeJson(body, data, len)) {
                req->send(400, "application/json", "{\"error\":\"bad json\"}");
                return;
            }
            String file = body["file"] | "";
            if (file.length() == 0) {
                req->send(400, "application/json", "{\"error\":\"missing file\"}");
                return;
            }
            // Orden importante: target ANTES, flag DESPUÉS (ver nota arriba).
            g_learn_target = file;
            g_learn_armed = true;
            Serial.printf("[learn] armado, esperando tarjeta para %s\n", file.c_str());
            req->send(200, "application/json", "{\"ok\":true}");
        });

    // Cancelar el modo aprender: DELETE /api/learn
    server.on("/api/learn", HTTP_DELETE, [](AsyncWebServerRequest* req) {
        g_learn_armed = false;
        Serial.println("[learn] cancelado");
        req->send(200, "application/json", "{\"ok\":true}");
    });

    // Borrar un mapeo: DELETE /api/mappings?uid=AABBCCDD
    // (ESPAsyncWebServer no soporta :params en el path, así que va por query.)
    server.on("/api/mappings", HTTP_DELETE, [](AsyncWebServerRequest* req) {
        if (!req->hasParam("uid")) {
            req->send(400, "application/json", "{\"error\":\"missing uid\"}");
            return;
        }
        String uid = req->getParam("uid")->value();
        uid.toUpperCase();
        if (!g_mappings[uid].is<const char*>()) {
            req->send(404, "application/json", "{\"error\":\"not found\"}");
            return;
        }
        g_mappings.as<JsonObject>().remove(uid);
        saveMappings();
        // Si el UID borrado es justo el que está sonando, paramos el audio.
        if (uid == g_current_uid) {
            audio::stop();
            g_current_uid = "";
        }
        req->send(200, "application/json", "{\"ok\":true}");
    });

    // Upload de canciones a /songs en SPIFFS. Ojo: ejecutar
    // `pio run -t uploadfs` borra todo SPIFFS y reescribe lo que haya en
    // data/ — las canciones subidas por web se pierden en ese caso.
    server.on("/api/upload", HTTP_POST,
        [](AsyncWebServerRequest* req) {
            req->send(200, "application/json", "{\"ok\":true}");
        },
        [](AsyncWebServerRequest* req, String filename, size_t index,
           uint8_t* data, size_t len, bool final) {
            static File up;
            if (index == 0) {
                String path = "/songs/" + filename;
                if (SPIFFS.exists(path)) SPIFFS.remove(path);
                up = SPIFFS.open(path, FILE_WRITE);
            }
            if (up) up.write(data, len);
            if (final && up) up.close();
        });

    server.begin();
}

// ----------------------------------------------------------------- Setup ---
void setup() {
    Serial.begin(115200);
    delay(200);
    Serial.println("\n[boot] RFID Music Toy");

    // SPI para el RC522 (las canciones ya no están en SD, viven en SPIFFS).
    SPI.begin();

    // RC522
    rfid.PCD_Init();
    Serial.println("[rfid] RC522 listo");

    // Self-test del cableado: leemos el registro de versión por SPI. Los
    // valores válidos para un RC522 genuino son 0x91 (v1.0) y 0x92 (v2.0).
    // 0x00 o 0xFF significan "el chip no responde" → casi siempre cable
    // mal apretado, intercambio MISO/MOSI, o falta de alimentación.
    byte rfid_version = rfid.PCD_ReadRegister(MFRC522::VersionReg);
    Serial.printf("[rfid] VersionReg = 0x%02X ", rfid_version);
    if (rfid_version == 0x00 || rfid_version == 0xFF) {
        Serial.println("(NO RESPONDE - revisar cableado del RC522)");
    } else {
        Serial.println("(OK)");
    }

    // Ganancia de antena al máximo (48 dB). Por defecto está en 33 dB, lo
    // que con módulos baratos (antena pobre) o tags marginales puede no
    // alcanzar. No tiene contraindicaciones serias.
    rfid.PCD_SetAntennaGain(MFRC522::RxGain_max);

    // Forzar encendido explícito de la antena. PCD_Init() supuestamente la
    // deja prendida, pero en algunos clones del RC522 no lo hace bien.
    rfid.PCD_AntennaOn();

    // Verificar el estado real del driver de la antena. TxControlReg bits
    // 0 y 1 manejan los drivers Tx1/Tx2; ambos deben estar en 1 para que
    // la antena emita el campo de 13.56 MHz que despierta los tags. Si
    // TxControl = 0x83 (0b10000011) la antena está OK. Si es 0x80
    // (0b10000000) los drivers están apagados → no detecta nada nunca.
    byte tx_control = rfid.PCD_ReadRegister(MFRC522::TxControlReg);
    Serial.printf("[rfid] TxControlReg = 0x%02X ", tx_control);
    if ((tx_control & 0x03) == 0x03) {
        Serial.println("(antena ON)");
    } else {
        Serial.println("(antena OFF - problema)");
    }

    // SPIFFS: hostea index.html, mappings.json y las canciones bajo /songs/.
    if (!SPIFFS.begin(true)) {
        Serial.println("[spiffs] ERROR montando SPIFFS");
    } else {
        Serial.printf("[spiffs] ok (total=%u, used=%u)\n",
                      (unsigned)SPIFFS.totalBytes(),
                      (unsigned)SPIFFS.usedBytes());
        loadMappings();
    }

    // WiFi AP. Por ahora STA queda apagado porque no la usamos.
    WiFi.mode(WIFI_AP);
    WiFi.softAP(AP_SSID, AP_PASSWORD);
    Serial.print("[wifi] AP IP: ");
    Serial.println(WiFi.softAPIP());

    setupWebServer();
    Serial.println("[web] servidor http iniciado");

    // A2DP source DESACTIVADO — queda parqueado hasta migrar a I2S DAC.
    //
    // La librería ESP32-A2DP en modo source tiene problemas conocidos
    // con la versión actual de Arduino-ESP32 y muchos parlantes BT
    // comerciales: el inquiry no encuentra dispositivos y la conexión
    // directa por MAC devuelve ESP_ERR_INVALID_STATE (259). Probamos
    // varias combinaciones (SSP enabled, set_auto_reconnect con la MAC
    // pre-cargada, etc.) sin éxito.
    //
    // Plan: cambiar la salida de audio a I2S + DAC MAX98357A, que es
    // mucho más confiable, no comparte radio con WiFi, y bypasea todo
    // el problema. La cadena MP3 -> PCM ya está armada, solo hay que
    // cambiar el "sumidero" de A2DPStream a I2SStream.
    // audio::begin(BT_SPEAKER_NAME);
    Serial.println("[audio] DESACTIVADO (parqueado, migrar a I2S DAC)");
}

// ------------------------------------------------------------------ Loop ---
// Devuelve true si hay una tarjeta apoyada en el lector. Si pudo leer su UID
// (caso "tarjeta nueva"), lo escribe en `outUid`. Si la tarjeta ya estaba en
// HALT (porque la habíamos leído en un poll anterior), igual responde a WUPA
// y la consideramos "presente" aunque no rellenemos outUid.
static bool isCardPresent(String& outUid) {
    // Caso 1: tarjeta nueva — REQA + select normal.
    if (rfid.PICC_IsNewCardPresent() && rfid.PICC_ReadCardSerial()) {
        outUid = uidToHex(rfid.uid);
        rfid.PICC_HaltA();
        rfid.PCD_StopCrypto1();
        return true;
    }
    // Caso 2: misma tarjeta ya conocida y en HALT — REQA no la despierta,
    // pero WUPA sí. Sirve para detectar "sigue presente".
    byte atqa[2];
    byte atqaSize = sizeof(atqa);
    if (rfid.PICC_WakeupA(atqa, &atqaSize) == MFRC522::STATUS_OK) {
        if (rfid.PICC_ReadCardSerial()) {
            outUid = uidToHex(rfid.uid);
        }
        rfid.PICC_HaltA();
        rfid.PCD_StopCrypto1();
        return true;
    }
    return false;
}

static int g_absent_count = 0;

static void pollRfid() {
    String detected;
    bool present = isCardPresent(detected);

    if (present) {
        g_absent_count = 0;

        if (detected.length() > 0) {
            g_last_uid = detected;

            if (detected != g_current_uid) {
                // Tarjeta nueva (o cambio de tarjeta sin retirar la anterior).
                g_current_uid = detected;
                Serial.printf("[rfid] tarjeta: %s\n", detected.c_str());

                if (g_learn_armed) {
                    // Consumimos el modo aprender: copiamos el target a una
                    // local, bajamos el flag, y recién entonces tocamos
                    // g_mappings. Así no leemos g_learn_target después de
                    // que el handler web haya podido limpiarlo.
                    String target = g_learn_target;
                    g_learn_armed = false;
                    g_mappings[detected] = target;
                    saveMappings();
                    Serial.printf("[learn] %s -> %s\n",
                                  detected.c_str(), target.c_str());
                    // Tocamos la canción asignada como confirmación auditiva.
                    audio::play(target);
                } else if (g_mappings[detected].is<const char*>()) {
                    const char* path = g_mappings[detected];
                    audio::play(String(path));
                } else {
                    Serial.println("[rfid] sin mapeo, esperando asignación desde la web");
                }
            }
        }
        // Si present==true pero detected está vacío, es la misma tarjeta de
        // antes confirmando presencia: no hacemos nada, dejamos sonar.
        return;
    }

    // No detectada en este poll. Sólo nos importa si había algo antes.
    if (g_current_uid.length() == 0) return;

    g_absent_count++;
    if (g_absent_count >= RFID_ABSENT_THRESHOLD) {
        Serial.printf("[rfid] tarjeta retirada (%s)\n", g_current_uid.c_str());
        g_current_uid = "";
        g_absent_count = 0;
        audio::stop();
    }
}

void loop() {
    // El bombeo de audio tiene que correr siempre, no sólo cuando hay tarjeta.
    audio::loop();

    // Polling RFID throttled: SPI al RC522 no más rápido que cada 100 ms.
    static uint32_t last_poll = 0;
    uint32_t now = millis();
    if (now - last_poll >= RFID_POLL_INTERVAL_MS) {
        last_poll = now;
        pollRfid();
    }
}
