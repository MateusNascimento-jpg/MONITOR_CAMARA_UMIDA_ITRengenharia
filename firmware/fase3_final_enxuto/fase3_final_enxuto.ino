/*
 * ITR Monitor Ambiental — Versao Final Enxuta (ESP32 + Sensor + OLED Opcional)
 * Sem LEDs, buzzer ou botao fisico.
 * Deteccao automatica no boot:
 *   - OLED SSD1306 128x64 (0x3C) via I2C (opcional; funciona sem telinha)
 *   - SHT4x (0x44) via I2C (temperatura + umidade + CRC8)
 *   - SHT3x (0x44 ou 0x45) via I2C (temperatura + umidade + CRC8)
 *   - DS18B20 via 1-Wire (apenas temperatura; resistor 4,7 kOhm entre DATA e 3V3)
 *
 * Placa: "ESP32 Dev Module" | Monitor Serial: 115200
 * Bibliotecas:
 *   - "Adafruit SSD1306" + "Adafruit GFX Library"
 *   - "ArduinoJson" (Benoit Blanchon, versao 7)
 *   - Opcional: "OneWire" (para DS18B20 em 1-Wire)
 *
 * Arquivos na pasta:
 *   fase3_final_enxuto.ino | segredos.h | certificados.h | logo_itr.h
 */
#include <Wire.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <time.h>
#include <math.h>
#include <string.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"
#include "soc/rtc.h"
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include "segredos.h"
#include "certificados.h"
#include "logo_itr.h"

// ---- Suporte opcional a 1-Wire (DS18B20) -----------------------------------
// Desligado: o DS18B20 nao mede umidade e a API recusa umid null (400), entao a
// leitura seria descartada. Ligar so depois que o servidor aceitar leitura sem umidade.
#define HABILITAR_ONEWIRE 0
#if HABILITAR_ONEWIRE && defined(__has_include)
  #if __has_include(<OneWire.h>)
    #include <OneWire.h>
    #define TEM_ONEWIRE_LIB 1
  #else
    #define TEM_ONEWIRE_LIB 0
  #endif
#else
  #define TEM_ONEWIRE_LIB 0
#endif

// ---- Pinos -----------------------------------------------------------------
#define PINO_SDA     21
#define PINO_SCL     22
#define PINO_ONEWIRE 4   // DS18B20 (DATA -> pino com pull-up 4,7 kOhm para 3V3)

// ---- I2C -------------------------------------------------------------------
const uint32_t I2C_HZ = 50000;
#define OLED_ADDR  0x3C
Adafruit_SSD1306 display(128, 64, &Wire, -1, I2C_HZ, I2C_HZ);

#if TEM_ONEWIRE_LIB
OneWire ds18Wire(PINO_ONEWIRE);
uint8_t ds18Addr[8];
#endif

// ---- Wi-Fi -----------------------------------------------------------------
const wifi_power_t POTENCIA_WIFI = WIFI_POWER_13dBm;

// ---- Identificacao e tempos -------------------------------------------------
const char*         DEVICE_ID            = "camara-01";
const unsigned long INTERVALO_LEITURA_MS = 2000;
const unsigned long INTERVALO_ENVIO_MS   = 10UL * 60UL * 1000UL;
const unsigned long INTERVALO_FILA_MS    = 3000;
const unsigned long ESPERA_APOS_FALHA_MS = 60000;
const unsigned long RECONEXAO_WIFI_MS    = 15000;
const uint8_t       FALHAS_PARA_ERRO     = 3;
const uint16_t      TAM_FILA             = 144;
const time_t        EPOCH_MINIMO         = 1700000000;
const uint32_t      WDT_TIMEOUT_S        = 60;  // maior que um envio lento (DNS + conexao + TLS + resposta)

// ---- Tipos de Sensor Detectados --------------------------------------------
enum TipoSensor : uint8_t {
  SENSOR_NENHUM = 0,
  SENSOR_SHT4X,
  SENSOR_SHT3X,
  SENSOR_DS18B20
};

TipoSensor tipoSensor = SENSOR_NENHUM;
uint8_t    addrSensor = 0;

// ---- Estados e limites -----------------------------------------------------
enum Estado : uint8_t { OTIMO = 0, BOM, MEDIO, RUIM, ALERTA, ERRO };

struct Faixa { float min, max; };
struct Limites {
  Faixa tOtimo, tBom, tMedio, tRuim;
  float uOtimo, uBom, uMedio, uRuim;
  float histT, histU;
};

const Limites LIMITES_PADRAO = {
  {21.0f, 25.0f}, {20.0f, 26.0f}, {20.0f, 28.0f}, {20.0f, 30.0f},
  95.0f, 90.0f, 85.0f, 80.0f,
  0.3f, 1.0f
};
Limites lim = LIMITES_PADRAO;

// ---- Rede e Fila -----------------------------------------------------------
enum StatusRede : uint8_t { REDE_OFF, REDE_SEM_API, REDE_OK, REDE_CHAVE };
enum ResultadoEnvio : uint8_t { ENVIO_OK, ENVIO_REJEITADO, ENVIO_FALHOU };

struct LeituraPendente {
  time_t ts;
  float  temp;
  float  umid;
  bool   mudanca;
};

WiFiClientSecure clienteTls;
Preferences      prefs;
StatusRede       statusRede = REDE_OFF;

LeituraPendente fila[TAM_FILA];
uint16_t filaInicio = 0;
uint16_t filaQtd    = 0;

// ---- Estado de execucao ----------------------------------------------------
bool     oledOk              = false;
bool     temLeitura          = false;
bool     temUmidade          = false;
float    ultimaTemp          = 0.0f;
float    ultimaUmid          = NAN;
int      nivelTAnt           = -1;
int      nivelUAnt           = -1;
uint8_t  falhasSeguidas      = 0;
Estado   estadoAtual         = OTIMO;
int      estadoAnterior      = -1;
bool     wifiConectado       = false;
// Detector de queda de tensao: desligado so enquanto o radio liga (pico de corrente),
// religado ao conectar ou apos DETECTOR_OFF_MAX_MS. Fonte fraca continua sendo o problema real.
const unsigned long DETECTOR_OFF_MAX_MS = 60000;
uint32_t detectorSalvo   = 0;
unsigned long detectorDesligadoEm = 0;
bool     detectorDesligado = false;
bool     primeiroEnvio       = true;
uint8_t  tentativasReconexao = 0;

unsigned long ultimaLeitura       = 0;
unsigned long ultimoEnvio         = 0;
unsigned long ultimaTentativaFila = 0;
unsigned long ultimaFalhaEnvio    = 0;
bool          houveFalhaEnvio     = false;
unsigned long ultimaReconexao     = 0;

// Cache de renderizacao do OLED
Estado     telaUltEstado  = (Estado)255;
StatusRede telaUltRede    = (StatusRede)255;
bool       telaUltTemLeit = false;
bool       telaUltTemUmid = false;
int16_t    telaUltTempDec = -32768;
int16_t    telaUltUmidDec = -32768;

// Diagnostico
const char*      motivoFalhaSensor = "";
volatile uint8_t motivoDesconexao  = 0;
volatile bool    houveDesconexao   = false;
bool             pedirVarredura    = false;
unsigned long    ultimaVarredura   = 0;
bool             relogioAvisado    = false;

void desenharTela(bool forcar = false);

// =============================================================================
// Classificacao e Histerese
// =============================================================================
uint8_t nivelTemp(float t) {
  if (t >= lim.tOtimo.min && t <= lim.tOtimo.max) return OTIMO;
  if (t >= lim.tBom.min   && t <  lim.tBom.max)   return BOM;
  if (t >= lim.tMedio.min && t <  lim.tMedio.max) return MEDIO;
  if (t >= lim.tRuim.min  && t <  lim.tRuim.max)  return RUIM;
  return ALERTA;
}

uint8_t nivelUmid(float u) {
  if (u >= lim.uOtimo) return OTIMO;
  if (u >= lim.uBom)   return BOM;
  if (u >= lim.uMedio) return MEDIO;
  if (u >= lim.uRuim)  return RUIM;
  return ALERTA;
}

uint8_t comHisterese(uint8_t (*fn)(float), float valor, float margem, int anterior) {
  uint8_t bruto = fn(valor);
  if (anterior < 0 || bruto >= anterior) return bruto;
  uint8_t a = fn(valor - margem);
  uint8_t b = fn(valor + margem);
  uint8_t pessimista = (a > b) ? a : b;
  uint8_t candidato  = (bruto > pessimista) ? bruto : pessimista;
  return (candidato < (uint8_t)anterior) ? candidato : (uint8_t)anterior;
}

const char* nomeEstado(Estado e) {
  switch (e) {
    case OTIMO:  return "OTIMO";
    case BOM:    return "BOM";
    case MEDIO:  return "MEDIO";
    case RUIM:   return "RUIM";
    case ALERTA: return "ALERTA";
    default:     return "ERRO";
  }
}

const char* nomeSensor(TipoSensor s) {
  switch (s) {
    case SENSOR_SHT4X:   return "SHT4x (I2C)";
    case SENSOR_SHT3X:   return "SHT3x (I2C)";
    case SENSOR_DS18B20: return "DS18B20 (1-Wire)";
    default:             return "Nenhum";
  }
}

// =============================================================================
// Limites (NVS e API)
// =============================================================================
bool limitesValidos(const Limites &l) {
  const float v[] = {
    l.tOtimo.min, l.tOtimo.max, l.tBom.min, l.tBom.max,
    l.tMedio.min, l.tMedio.max, l.tRuim.min, l.tRuim.max,
    l.uOtimo, l.uBom, l.uMedio, l.uRuim, l.histT, l.histU
  };
  for (float x : v) {
    if (isnan(x) || isinf(x)) return false;
  }
  if (l.tOtimo.min >= l.tOtimo.max) return false;
  if (l.tBom.min   > l.tOtimo.min || l.tBom.max   < l.tOtimo.max) return false;
  if (l.tMedio.min > l.tBom.min   || l.tMedio.max < l.tBom.max)   return false;
  if (l.tRuim.min  > l.tMedio.min || l.tRuim.max  < l.tMedio.max) return false;
  if (!(l.uOtimo >= l.uBom && l.uBom >= l.uMedio && l.uMedio >= l.uRuim)) return false;
  if (l.uRuim < 0.0f || l.uOtimo > 100.0f) return false;
  if (l.histT < 0.0f || l.histT > 5.0f || l.histU < 0.0f || l.histU > 10.0f) return false;
  return true;
}

void carregarLimitesSalvos() {
  prefs.begin("itr", true);
  Limites salvo;
  bool ok = (prefs.getBytesLength("lim") == sizeof(Limites)) &&
            (prefs.getBytes("lim", &salvo, sizeof(Limites)) == sizeof(Limites)) &&
            limitesValidos(salvo);
  prefs.end();
  if (ok) {
    lim = salvo;
    Serial.println("[limites] carregados da memoria");
  } else {
    Serial.println("[limites] usando o padrao de fabrica");
  }
}

inline float lerNumeroJson(JsonVariantConst v) {
  return v.is<float>() ? v.as<float>() : NAN;
}

void aplicarLimitesDaResposta(const char *json) {
  JsonDocument doc;
  if (deserializeJson(doc, json)) return;
  JsonVariantConst l = doc["limites"];
  if (l.isNull()) return;

  Limites novo;
  novo.tOtimo = { lerNumeroJson(l["temp"]["otimo"]["min"]), lerNumeroJson(l["temp"]["otimo"]["max"]) };
  novo.tBom   = { lerNumeroJson(l["temp"]["bom"]["min"]),   lerNumeroJson(l["temp"]["bom"]["max"]) };
  novo.tMedio = { lerNumeroJson(l["temp"]["medio"]["min"]), lerNumeroJson(l["temp"]["medio"]["max"]) };
  novo.tRuim  = { lerNumeroJson(l["temp"]["ruim"]["min"]),  lerNumeroJson(l["temp"]["ruim"]["max"]) };
  novo.uOtimo = lerNumeroJson(l["umid"]["otimo"]);
  novo.uBom   = lerNumeroJson(l["umid"]["bom"]);
  novo.uMedio = lerNumeroJson(l["umid"]["medio"]);
  novo.uRuim  = lerNumeroJson(l["umid"]["ruim"]);
  novo.histT  = lerNumeroJson(l["histerese"]["temp"]);
  novo.histU  = lerNumeroJson(l["histerese"]["umid"]);

  if (!limitesValidos(novo)) return;
  if (memcmp(&novo, &lim, sizeof(Limites)) == 0) return;

  lim = novo;
  prefs.begin("itr", false);
  prefs.putBytes("lim", &lim, sizeof(Limites));
  prefs.end();
  Serial.println("[limites] atualizados pelo servidor e salvos na memoria");
}

// =============================================================================
// Sensores: SHT4x, SHT3x e DS18B20 (Deteccao + Leitura)
// =============================================================================
uint8_t crc8Sensirion(const uint8_t *dados, uint8_t len) {
  uint8_t crc = 0xFF;
  for (uint8_t i = 0; i < len; i++) {
    crc ^= dados[i];
    for (uint8_t b = 0; b < 8; b++) {
      crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
    }
  }
  return crc;
}

bool lerSht4x(uint8_t addr, float &tempC, float &umid) {
  Wire.beginTransmission(addr);
  Wire.write(0xFD);
  uint8_t r = Wire.endTransmission();
  if (r != 0) {
    motivoFalhaSensor = (r == 2) ? "SHT4x nao respondeu (confira 3V3, GND, SDA/SCL)"
                      : (r == 5) ? "tempo esgotado no I2C"
                                 : "erro no I2C ao enviar comando SHT4x";
    return false;
  }

  delay(10);
  if (Wire.requestFrom(addr, (uint8_t)6) != 6) {
    motivoFalhaSensor = "resposta incompleta do SHT4x";
    return false;
  }

  uint8_t buf[6];
  for (int i = 0; i < 6; i++) buf[i] = Wire.read();

  if (crc8Sensirion(buf, 2) != buf[2] || crc8Sensirion(buf + 3, 2) != buf[5]) {
    motivoFalhaSensor = "falha de CRC no SHT4x";
    return false;
  }

  uint16_t rawT = ((uint16_t)buf[0] << 8) | buf[1];
  uint16_t rawU = ((uint16_t)buf[3] << 8) | buf[4];
  tempC = -45.0f + 175.0f * (float)rawT / 65535.0f;
  umid  =  -6.0f + 125.0f * (float)rawU / 65535.0f;
  if (umid < 0.0f)   umid = 0.0f;
  if (umid > 100.0f) umid = 100.0f;
  return true;
}

bool lerSht3x(uint8_t addr, float &tempC, float &umid) {
  Wire.beginTransmission(addr);
  Wire.write(0x24);
  Wire.write(0x00);
  uint8_t r = Wire.endTransmission();
  if (r != 0) {
    motivoFalhaSensor = "erro no I2C ao enviar comando SHT3x";
    return false;
  }

  delay(16);
  if (Wire.requestFrom(addr, (uint8_t)6) != 6) {
    motivoFalhaSensor = "resposta incompleta do SHT3x";
    return false;
  }

  uint8_t buf[6];
  for (int i = 0; i < 6; i++) buf[i] = Wire.read();

  if (crc8Sensirion(buf, 2) != buf[2] || crc8Sensirion(buf + 3, 2) != buf[5]) {
    motivoFalhaSensor = "falha de CRC no SHT3x";
    return false;
  }

  uint16_t rawT = ((uint16_t)buf[0] << 8) | buf[1];
  uint16_t rawU = ((uint16_t)buf[3] << 8) | buf[4];
  tempC = -45.0f + 175.0f * (float)rawT / 65535.0f;
  umid  = 100.0f * (float)rawU / 65535.0f;
  if (umid < 0.0f)   umid = 0.0f;
  if (umid > 100.0f) umid = 100.0f;
  return true;
}

#if TEM_ONEWIRE_LIB
bool lerDs18b20(float &tempC) {
  ds18Wire.reset();
  ds18Wire.select(ds18Addr);
  ds18Wire.write(0x44, 1);
  delay(750);

  if (!ds18Wire.reset()) {
    motivoFalhaSensor = "DS18B20 nao respondeu no barramento 1-Wire";
    return false;
  }
  ds18Wire.select(ds18Addr);
  ds18Wire.write(0xBE);

  uint8_t data[9];
  for (uint8_t i = 0; i < 9; i++) data[i] = ds18Wire.read();
  if (OneWire::crc8(data, 8) != data[8]) {
    motivoFalhaSensor = "falha de CRC no DS18B20";
    return false;
  }

  int16_t raw = ((int16_t)data[1] << 8) | data[0];
  tempC = (float)raw / 16.0f;
  return (tempC > -55.0f && tempC < 125.0f);
}
#endif

void iniciarI2C() {
  bool achouOled = false;

  Serial.print("[i2c] dispositivos:");
  for (uint8_t a = 1; a < 127; a++) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) {
      Serial.printf(" 0x%02X", a);
      if (a == OLED_ADDR) achouOled = true;
    }
  }
  Serial.println();

  if (achouOled) {
    oledOk = display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR, true, false);
    if (!oledOk) Serial.println("[oled] falha ao iniciar no 0x3C");
  } else {
    oledOk = false;
    Serial.println("[oled] 0x3C nao encontrado (seguindo sem telinha)");
  }
}

// Chamada a cada ciclo enquanto nao houver sensor (ex.: fio solto na hora de ligar)
void detectarSensor() {
  float tTeste = NAN, uTeste = NAN;
  if (lerSht4x(0x44, tTeste, uTeste)) {
    tipoSensor = SENSOR_SHT4X;
    addrSensor = 0x44;
    temUmidade = true;
  } else if (lerSht3x(0x44, tTeste, uTeste)) {
    tipoSensor = SENSOR_SHT3X;
    addrSensor = 0x44;
    temUmidade = true;
  } else if (lerSht3x(0x45, tTeste, uTeste)) {
    tipoSensor = SENSOR_SHT3X;
    addrSensor = 0x45;
    temUmidade = true;
  }

#if TEM_ONEWIRE_LIB
  if (tipoSensor == SENSOR_NENHUM && PINO_ONEWIRE >= 0) {
    ds18Wire.reset_search();
    if (ds18Wire.search(ds18Addr) && OneWire::crc8(ds18Addr, 7) == ds18Addr[7]) {
      tipoSensor = SENSOR_DS18B20;
      addrSensor = ds18Addr[0];
      temUmidade = false;
    }
  }
#endif

  if (tipoSensor != SENSOR_NENHUM) Serial.printf("[sensor] detectado: %s (0x%02X)\n", nomeSensor(tipoSensor), addrSensor);
}

bool lerSensorGlobal(float &tempC, float &umid, bool &temUmid) {
  temUmid = temUmidade;
  umid = NAN;
  switch (tipoSensor) {
    case SENSOR_SHT4X:
      return lerSht4x(addrSensor, tempC, umid);
    case SENSOR_SHT3X:
      return lerSht3x(addrSensor, tempC, umid);
#if TEM_ONEWIRE_LIB
    case SENSOR_DS18B20:
      return lerDs18b20(tempC);
#endif
    default:
      motivoFalhaSensor = "nenhum sensor compativel detectado";
      return false;
  }
}

// =============================================================================
// Display OLED Opcional
// =============================================================================
void textoCentralizado(const char *txt, uint8_t tamanho, int16_t y) {
  int16_t x1, y1;
  uint16_t w, h;
  display.setTextSize(tamanho);
  display.getTextBounds(txt, 0, 0, &x1, &y1, &w, &h);
  display.setCursor((128 - (int16_t)w) / 2, y);
  display.print(txt);
}

void mostrarAbertura() {
  if (!oledOk) return;
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  textoCentralizado("MONITOR AMBIENTAL", 1, 2);
  display.drawBitmap(LOGO_ITR_X, LOGO_ITR_Y, LOGO_ITR, LOGO_ITR_LARGURA, LOGO_ITR_ALTURA, SSD1306_WHITE);
  display.display();
  delay(2000);
}

const char* rotuloRede() {
  switch (statusRede) {
    case REDE_OK:      return "NET";
    case REDE_SEM_API: return "API";
    case REDE_CHAVE:   return "KEY";
    default:           return "OFF";
  }
}

void desenharTela(bool forcar) {
  if (!oledOk) return;

  bool temU = temLeitura && temUmidade && !isnan(ultimaUmid);
  int16_t tempDec = temLeitura ? (int16_t)lroundf(ultimaTemp * 10.0f) : -32768;
  int16_t umidDec = temU       ? (int16_t)lroundf(ultimaUmid * 10.0f) : -32768;

  if (!forcar &&
      estadoAtual == telaUltEstado &&
      statusRede  == telaUltRede &&
      temLeitura  == telaUltTemLeit &&
      temU        == telaUltTemUmid &&
      tempDec     == telaUltTempDec &&
      umidDec     == telaUltUmidDec) {
    return;
  }

  telaUltEstado  = estadoAtual;
  telaUltRede    = statusRede;
  telaUltTemLeit = temLeitura;
  telaUltTemUmid = temU;
  telaUltTempDec = tempDec;
  telaUltUmidDec = umidDec;

  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  display.setTextSize(1);
  display.setCursor(0, 0);
  display.print("STATUS: ");
  display.print((temLeitura || estadoAtual == ERRO) ? nomeEstado(estadoAtual) : "...");
  display.setCursor(110, 0);
  display.print(rotuloRede());
  display.drawLine(0, 11, 127, 11, SSD1306_WHITE);

  if (estadoAtual == ERRO) {
    textoCentralizado("ERRO", 2, 20);
    textoCentralizado("Sem leitura sensor", 1, 44);
  } else if (!temLeitura) {
    textoCentralizado("Aguardando sensor", 1, 34);
  } else {
    display.setTextSize(1);
    display.setCursor(0, 18);
    display.print("TEMP:");
    display.setTextSize(2);
    display.setCursor(38, 16);
    display.printf("%.1f", ultimaTemp);
    display.setTextSize(1);
    display.print(" C");

    display.setTextSize(1);
    display.setCursor(0, 44);
    display.print("UMID:");
    if (temU) {
      display.setTextSize(2);
      display.setCursor(38, 42);
      display.printf("%.1f", ultimaUmid);
      display.setTextSize(1);
      display.print(" %");
    } else {
      display.setCursor(38, 44);
      display.print("N/A (so temp)");
    }
  }
  display.display();
}

// =============================================================================
// Rede, HTTPS e Fila Offline
// =============================================================================
inline bool relogioOk() {
  return time(nullptr) > EPOCH_MINIMO;
}

const char* explicarDesconexao(uint8_t motivo) {
  switch (motivo) {
    case 2:   return "autenticacao expirou";
    case 8:   return "desconectado pelo proprio ESP32";
    case 15:  return "senha incorreta (handshake 4-way falhou)";
    case 200: return "sinal do roteador perdido (fraco ou desligado)";
    case 201: return "rede nao encontrada (nome errado, longe, ou so 5 GHz)";
    case 202: return "autenticacao recusada (senha ou seguranca da rede)";
    case 203: return "associacao recusada pelo roteador";
    case 204: return "tempo esgotado no handshake (senha incorreta?)";
    case 205: return "falha de conexao";
    default:  return "motivo nao mapeado";
  }
}

void aoEventoWifi(arduino_event_id_t evento, arduino_event_info_t info) {
  if (evento == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
    motivoDesconexao = info.wifi_sta_disconnected.reason;
    houveDesconexao = true;
  }
}

void varrerRedes() {
  Serial.println("[wifi] procurando redes visiveis...");
  int n = WiFi.scanNetworks();
  if (n <= 0) {
    Serial.println("[wifi] nenhuma rede encontrada");
  } else {
    bool achou = false;
    for (int i = 0; i < n; i++) {
      bool essa = (strcmp(WiFi.SSID(i).c_str(), WIFI_SSID) == 0);
      achou |= essa;
      Serial.printf("  %s\"%s\"  sinal %d dBm  canal %d\n",
                    essa ? ">> " : "   ", WiFi.SSID(i).c_str(), WiFi.RSSI(i), WiFi.channel(i));
    }
    if (!achou) {
      Serial.printf("[wifi] a rede \"%s\" NAO apareceu na lista\n", WIFI_SSID);
    }
  }
  WiFi.scanDelete();
}

void religarDetector(const char *porque) {
  if (!detectorDesligado) return;
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, detectorSalvo);
  detectorDesligado = false;
  Serial.printf("[energia] detector de queda religado (%s)\n", porque);
}

void cuidarDoWifi(unsigned long agora) {
  if (detectorDesligado && WiFi.status() == WL_CONNECTED) religarDetector("Wi-Fi conectado");
  if (detectorDesligado && agora - detectorDesligadoEm >= DETECTOR_OFF_MAX_MS) religarDetector("tempo esgotado");

  if (houveDesconexao) {
    houveDesconexao = false;
    uint8_t m = motivoDesconexao;
    Serial.printf("[wifi] falhou/desconectou: codigo %u — %s\n", m, explicarDesconexao(m));
    if (m == 201 || m == 200) pedirVarredura = true;
  }

  if (WiFi.status() == WL_CONNECTED) {
    tentativasReconexao = 0;
    pedirVarredura = false;
    if (!wifiConectado) {
      wifiConectado = true;
      houveFalhaEnvio = false;
      Serial.printf("[wifi] conectado, IP %s, sinal %d dBm\n",
                    WiFi.localIP().toString().c_str(), WiFi.RSSI());
      if (statusRede == REDE_OFF) {
        statusRede = REDE_SEM_API;
        desenharTela(false);
      }
    }
    if (!relogioAvisado && relogioOk()) {
      relogioAvisado = true;
      time_t t = time(nullptr);
      struct tm local;
      localtime_r(&t, &local);
      Serial.printf("[ntp] relogio sincronizado: %02d/%02d/%04d %02d:%02d\n",
                    local.tm_mday, local.tm_mon + 1, local.tm_year + 1900, local.tm_hour, local.tm_min);
    }
    return;
  }

  if (wifiConectado) {
    wifiConectado = false;
    statusRede = REDE_OFF;
    ultimaReconexao = agora;
    Serial.println("[wifi] conexao perdida");
    desenharTela(false);
  }

  if (pedirVarredura && (agora - ultimaVarredura >= 60000)) {
    pedirVarredura = false;
    ultimaVarredura = agora;
    WiFi.disconnect(false);
    varrerRedes();
    WiFi.begin(WIFI_SSID, WIFI_SENHA);
    ultimaReconexao = millis();
    return;
  }

  if (agora - ultimaReconexao >= RECONEXAO_WIFI_MS) {
    ultimaReconexao = agora;
    tentativasReconexao++;
    if (tentativasReconexao % 3 == 0) {
      Serial.printf("[wifi] reiniciando tentativa em \"%s\"...\n", WIFI_SSID);
      WiFi.disconnect(false);
      WiFi.begin(WIFI_SSID, WIFI_SENHA);
    } else {
      Serial.println("[wifi] tentando reconectar...");
      WiFi.reconnect();
    }
  }
}

void enfileirar(const LeituraPendente &l) {
  if (filaQtd == TAM_FILA) {
    filaInicio = (filaInicio + 1) % TAM_FILA;
    filaQtd--;
  }
  fila[(filaInicio + filaQtd) % TAM_FILA] = l;
  filaQtd++;
}

void guardarNaFila(float t, float u, bool mudanca) {
  if (!relogioOk()) return;
  enfileirar({ time(nullptr), t, u, mudanca });
  Serial.printf("[fila] guardada para reenvio (%u na fila)\n", filaQtd);
}

ResultadoEnvio enviar(float t, float u, bool mudanca, time_t ts) {
  if (WiFi.status() != WL_CONNECTED) return ENVIO_FALHOU;

  char corpo[240];
  const char *motivo = mudanca ? "mudanca_estado" : "periodico";
  char campoUmid[32];
  if (isnan(u)) {
    snprintf(campoUmid, sizeof(campoUmid), "null");
  } else {
    snprintf(campoUmid, sizeof(campoUmid), "%.2f", u);
  }

  int len = (ts > 0)
    ? snprintf(corpo, sizeof(corpo),
               "{\"device_id\":\"%s\",\"sensor\":\"%s\",\"temp\":%.2f,\"umid\":%s,\"motivo\":\"%s\",\"ts\":%ld}",
               DEVICE_ID, nomeSensor(tipoSensor), t, campoUmid, motivo, (long)ts)
    : snprintf(corpo, sizeof(corpo),
               "{\"device_id\":\"%s\",\"sensor\":\"%s\",\"temp\":%.2f,\"umid\":%s,\"motivo\":\"%s\"}",
               DEVICE_ID, nomeSensor(tipoSensor), t, campoUmid, motivo);

  if (len <= 0 || len >= (int)sizeof(corpo)) return ENVIO_REJEITADO;

  HTTPClient http;
  http.setConnectTimeout(8000);
  http.setTimeout(8000);
  if (!http.begin(clienteTls, API_URL)) return ENVIO_FALHOU;
  http.addHeader("Content-Type", "application/json");
  http.addHeader("x-api-key", API_KEY);

  int codigo = http.POST((uint8_t*)corpo, (size_t)len);
  String resposta = (codigo > 0) ? http.getString() : String();
  http.end();

  if (codigo == 200) {
    statusRede = REDE_OK;
    Serial.printf("[envio] %s %.2f C / %s%%%s -> 200\n",
                  motivo, t, campoUmid, ts > 0 ? " (da fila)" : "");
    aplicarLimitesDaResposta(resposta.c_str());
    return ENVIO_OK;
  }
  if (codigo == 401) {
    statusRede = REDE_CHAVE;
    Serial.println("[envio] 401: API_KEY recusada");
    return ENVIO_FALHOU;
  }
  if (codigo >= 400 && codigo < 500) {
    Serial.printf("[envio] %d rejeitado pelo servidor: %s\n", codigo, resposta.c_str());
    return ENVIO_REJEITADO;
  }

  statusRede = REDE_SEM_API;
  if (codigo < 0) {
    char erroTls[120] = "";
    clienteTls.lastError(erroTls, sizeof(erroTls));
    Serial.printf("[envio] falhou: %s | TLS: %s\n", HTTPClient::errorToString(codigo).c_str(), erroTls);
  } else {
    Serial.printf("[envio] falhou: servidor respondeu %d\n", codigo);
  }
  return ENVIO_FALHOU;
}

void enviarLeituraAtual(float t, float u, bool mudanca) {
  ultimoEnvio = millis();
  primeiroEnvio = false;
  bool comWifi = (WiFi.status() == WL_CONNECTED);
  ResultadoEnvio r = enviar(t, u, mudanca, 0);
  if (r == ENVIO_FALHOU) {
    if (comWifi) {
      houveFalhaEnvio = true;
      ultimaFalhaEnvio = millis();
    }
    // Sem hora certa a leitura nao entra na fila: tenta de novo em 1 min, nao em 10
    if (!relogioOk()) ultimoEnvio += ESPERA_APOS_FALHA_MS - INTERVALO_ENVIO_MS;
    guardarNaFila(t, u, mudanca);
  } else {
    houveFalhaEnvio = false;
  }
}

void cuidarDaFila(unsigned long agora) {
  if (filaQtd == 0 || WiFi.status() != WL_CONNECTED) return;
  unsigned long espera     = houveFalhaEnvio ? ESPERA_APOS_FALHA_MS : INTERVALO_FILA_MS;
  unsigned long referencia = houveFalhaEnvio ? ultimaFalhaEnvio : ultimaTentativaFila;
  if (agora - referencia < espera) return;

  ultimaTentativaFila = agora;
  const LeituraPendente &l = fila[filaInicio];
  ResultadoEnvio r = enviar(l.temp, l.umid, l.mudanca, l.ts);
  if (r == ENVIO_FALHOU) {
    houveFalhaEnvio = true;
    ultimaFalhaEnvio = millis();
    return;
  }

  houveFalhaEnvio = false;
  filaInicio = (filaInicio + 1) % TAM_FILA;
  filaQtd--;
  desenharTela(false);
  if (filaQtd == 0) Serial.println("[fila] todas as leituras pendentes foram enviadas");
}

// =============================================================================
// Ciclo de Leitura
// =============================================================================
void cicloDeLeitura() {
  float t, u;
  bool temU = false;
  if (tipoSensor == SENSOR_NENHUM) detectarSensor();
  if (lerSensorGlobal(t, u, temU)) {
    falhasSeguidas = 0;
    temLeitura = true;
    temUmidade = temU;
    ultimaTemp = t;
    ultimaUmid = temU ? u : NAN;

    uint8_t nt = comHisterese(nivelTemp, t, lim.histT, nivelTAnt);
    uint8_t nu = temU ? comHisterese(nivelUmid, u, lim.histU, nivelUAnt) : OTIMO;
    nivelTAnt = nt;
    if (temU) nivelUAnt = nu;
    estadoAtual = (Estado)(nt > nu ? nt : nu);

    if (temU) {
      Serial.printf("Temp: %.2f C | Umid: %.1f %% | Estado: %s | Rede: %s | Fila: %u\n",
                    t, u, nomeEstado(estadoAtual), rotuloRede(), filaQtd);
    } else {
      Serial.printf("Temp: %.2f C | Umid: N/A | Estado: %s | Rede: %s | Fila: %u\n",
                    t, nomeEstado(estadoAtual), rotuloRede(), filaQtd);
    }

    bool mudou = (estadoAnterior >= 0) && (estadoAtual != (Estado)estadoAnterior);
    estadoAnterior = estadoAtual;

    bool primeiroPronto = primeiroEnvio && (WiFi.status() == WL_CONNECTED);
    bool periodico      = !primeiroEnvio && (millis() - ultimoEnvio >= INTERVALO_ENVIO_MS);

    if (mudou) {
      Serial.println("[envio] estado mudou — enviando agora");
      enviarLeituraAtual(t, ultimaUmid, true);
    } else if (primeiroPronto || periodico) {
      enviarLeituraAtual(t, ultimaUmid, false);
    }
  } else {
    if (falhasSeguidas < 255) falhasSeguidas++;
    Serial.printf("Falha na leitura (%u seguida%s): %s\n",
                  falhasSeguidas, falhasSeguidas > 1 ? "s" : "", motivoFalhaSensor);
    if (falhasSeguidas >= FALHAS_PARA_ERRO) {
      estadoAtual = ERRO;
      nivelTAnt = -1;
      nivelUAnt = -1;
      estadoAnterior = -1;
    }
  }

  desenharTela(false);
}

// =============================================================================
// Setup e Loop
// =============================================================================
// O pacote ESP32 do Arduino vem fixo em cristal de 40 MHz. Em placa de 26 MHz tudo roda 35% lento
// (serial, I2C e Wi-Fi fora da frequencia). Mede o oscilador interno (~33 kHz) contra o cristal:
// periodo ~30 us = 40 MHz real; ~20 us = 26 MHz real. Se for 26, corrige e refaz o PLL.
float periodoCalibracaoUs = 0;
bool  cristalCorrigido    = false;
void corrigirCristal26MHz() {
  if (rtc_clk_xtal_freq_get() != SOC_XTAL_FREQ_40M) return;
  periodoCalibracaoUs = rtc_clk_cal(CLK_CAL_RC_FAST_D256, 100) / 524288.0f;  // Q13.19 -> us
  if (periodoCalibracaoUs < 12 || periodoCalibracaoUs > 24.5f) return;      // 0 = falhou; >24.5 = 40 MHz
  rtc_clk_xtal_freq_update(SOC_XTAL_FREQ_26M);
  cristalCorrigido = true;  // vale a partir da troca de PLL no setup
}

void setup() {
  corrigirCristal26MHz();
  setCpuFrequencyMhz(80);  // menos corrente que 240 (fonte fraca); tambem refaz o PLL com o cristal certo
  Serial.begin(115200);
  delay(400);
  Serial.println("ITR Monitor Ambiental - Versao Final Enxuta");
  Serial.printf("[boot] cristal %u MHz%s (calibracao %.1f us)\n", (unsigned)getXtalFrequencyMhz(),
                cristalCorrigido ? " - corrigido de 40" : "", periodoCalibracaoUs);
  if (esp_reset_reason() == ESP_RST_BROWNOUT) {
    Serial.println("[boot] QUEDA DE TENSAO (brownout): troque cabo/fonte ou baixe POTENCIA_WIFI");
  }

  carregarLimitesSalvos();

  Wire.begin(PINO_SDA, PINO_SCL);
  Wire.setClock(I2C_HZ);
  Wire.setTimeOut(50);
  iniciarI2C();
  mostrarAbertura();

  cicloDeLeitura();
  ultimaLeitura = millis();

  Serial.printf("[wifi] ligando o radio e conectando em \"%s\"...\n", WIFI_SSID);
  WiFi.onEvent(aoEventoWifi);
  detectorSalvo = READ_PERI_REG(RTC_CNTL_BROWN_OUT_REG);
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);
  detectorDesligado = true;
  detectorDesligadoEm = millis();
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setTxPower(POTENCIA_WIFI);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_SENHA);
  ultimaReconexao = millis();

  configTzTime("<-03>3", "a.st1.ntp.br", "pool.ntp.org");
  clienteTls.setCACert(CERTIFICADOS_RAIZ);
  clienteTls.setHandshakeTimeout(25);  // s; a 80 MHz passa de 8. O padrao (120) estouraria o watchdog e apagaria a fila
  Serial.println("[wifi] radio ligado");

#if ESP_ARDUINO_VERSION_MAJOR >= 3
  esp_task_wdt_config_t wdtCfg = {
    .timeout_ms = WDT_TIMEOUT_S * 1000,
    .idle_core_mask = 0,
    .trigger_panic = true
  };
  esp_task_wdt_reconfigure(&wdtCfg);
#else
  esp_task_wdt_init(WDT_TIMEOUT_S, true);
#endif
  esp_task_wdt_add(nullptr);
}

void loop() {
  esp_task_wdt_reset();
  unsigned long agora = millis();

  cuidarDoWifi(agora);

  if (agora - ultimaLeitura >= INTERVALO_LEITURA_MS) {
    ultimaLeitura = agora;
    cicloDeLeitura();
  }

  esp_task_wdt_reset();  // o ciclo acima pode ter feito um envio
  cuidarDaFila(millis());
}
