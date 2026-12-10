/************************************************************
 *  Monitoraggio Energetico ESP32 – B050
 *  Autore: Giuseppe Mian
 *
 *  - 6 x PZEM004T v3 (consumi + FV)
 *  - 1 sensore virtuale ENEL
 *  - WebServer
 *  - WiFiManager solo all'avvio
 *  - Nomi sensori persistenti
 *  - Reset selettivo contatori
 *  - Aggiornamento solo via seriale (OTA rimosso in B048)
 *
 *  B044 – correzioni gestione storico:
 *  - Fuso orario italiano (CET/CEST) invece di UTC
 *  - Storico potenza 24h spostato da NVS a LittleFS
 *    (gli 8 KB in NVS saturavano la partizione e facevano
 *     fallire i salvataggi dello storico giornaliero)
 *  - Nuovo formato record giornaliero (con Prelievo/Immissione
 *    ENEL) + migrazione automatica dei dati vecchi
 *  - Contatori ENEL virtuali salvati in flash
 *  - Nessun record duplicato dopo riavvio/OTA
 *  - Snapshot giornaliero solo con letture PZEM valide
 *  - Statistiche Oggi / 7 / 30 giorni calcolate per data
 *  - CSV avanzato e mensile: ordine e segno corretti,
 *    ultimo mese incluso, decimali con la virgola (Excel IT)
 *  - Reset PZEM non falsa piu' lo storico
 *  - Apostrofi nei nomi sensori non rompono piu' le pagine
 *
 *  B046:
 *  - Pulsante "Azzera storico" nella pagina Manutenzione
 *  - Nessun messaggio di errore NVS per chiavi non ancora salvate
 *
 *  B047:
 *  - Ogni sensore PZEM attivabile/disattivabile da CONFIG
 *  - I sensori disattivati non vengono interrogati e non compaiono
 *    in tabella, statistiche, grafici, CSV e manutenzione
 *  - Alla riattivazione il sensore riparte da zero nello storico
 *    (nessun picco falso)
 *
 *  B048:
 *  - Rimosso completamente l'OTA (libreria e codice)
 *
 *  B049:
 *  - Data/ora e stato sincronizzazione NTP visibili in pagina
 *  - Se NTP non e' raggiungibile, l'ora viene presa dal browser
 *    che apre la pagina (lo storico funziona anche senza Internet)
 *  - Configurazione di rete (IP, gateway, subnet, DNS)
 *    visibile e modificabile da CONFIG
 *
 *  B050:
 *  - Riconnessione WiFi automatica dopo l'avvio + controllo nel loop
 *    (riavvio di sicurezza dopo 30 minuti senza WiFi)
 *  - /settime: accetta solo date plausibili (2025 – 2064)
 *  - Reset WiFi: pagina di conferma prima del riavvio
 *  - Nomi sensori/titolo vuoti ignorati; testi troncati senza
 *    spezzare le lettere accentate (UTF-8)
 ************************************************************/


 // correzione problemi WiFi Manager dopo i test sul campo

#include <WiFi.h>
#include <WebServer.h>
#include <WiFiManager.h>
#include <Preferences.h>
#include <PZEM004Tv30.h>
#include <LittleFS.h>
#include <time.h>
#include <sys/time.h>
#include "esp_sntp.h"


/* ================== CONFIG ================== */
#define READ_INTERVAL         30000UL
#define FLASH_SAVE_INTERVAL 3600000UL

// ATTENZIONE: questa e' la password amministratore PREDEFINITA, uguale per tutti.
// Cambiala con una password personalizzata PRIMA di installare il dispositivo,
// poi ricompila e carica lo sketch. Non pubblicare mai la tua password reale.
#define RESET_PASSWORD "admin1234"

#define LedESP 2           // LED Onboard

// Controllo WiFi nel loop
#define WIFI_CHECK_INTERVAL      60000UL    // ogni 60 s, se scollegato, tenta la riconnessione
#define WIFI_RESTART_AFTER     1800000UL    // dopo 30 minuti senza WiFi: riavvio di sicurezza

// Limiti per l'ora inviata dal browser (/settime)
#define SETTIME_MIN 1735689600L   // 01/01/2025
#define SETTIME_MAX 2966371200LL   // 01/01/2064

// Fuso orario Italia con ora legale automatica
#define TZ_ITALIA "CET-1CEST,M3.5.0,M10.5.0/3"

/* ================== STORICO ================== */
#define HISTORY_POINTS   288
#define HISTORY_INTERVAL 300000UL  // 5 minuti
#define DAYS_HISTORY 40            // ~ 1 mese + margine
#define HIST_FILE "/hist.bin"

/* ================== SENSORI ================== */
#define NUM_PZEM        6
#define VIRTUAL_ENEL    6
#define NUM_SENSORS     7

/* ================== UART ================== */
#define PZEM1_RX 16
#define PZEM1_TX 17
#define PZEM2_RX 27
#define PZEM2_TX 26

HardwareSerial PZEMSerial1(1);
HardwareSerial PZEMSerial2(2);

/* ================== PZEM ================== */
PZEM004Tv30 pzem[NUM_PZEM] = {
  PZEM004Tv30(PZEMSerial1, PZEM1_RX, PZEM1_TX, 0x01),
  PZEM004Tv30(PZEMSerial1, PZEM1_RX, PZEM1_TX, 0x02),
  PZEM004Tv30(PZEMSerial1, PZEM1_RX, PZEM1_TX, 0x03),
  PZEM004Tv30(PZEMSerial2, PZEM2_RX, PZEM2_TX, 0x04),
  PZEM004Tv30(PZEMSerial2, PZEM2_RX, PZEM2_TX, 0x05),
  PZEM004Tv30(PZEMSerial2, PZEM2_RX, PZEM2_TX, 0x06)
};

/* ================== GLOBAL ================== */
WebServer server(80);
WiFiManager wm;
Preferences prefs;

unsigned long lastRead = 0;
unsigned long lastHistory = 0;
unsigned long lastFlashSave = 0;

float powerW[NUM_SENSORS] = {0};
float energyKWh[NUM_SENSORS] = {0};
float voltageV[NUM_SENSORS] = {0};
float currentA[NUM_SENSORS] = {0};
float frequencyHZ[NUM_SENSORS] = {0};
float pfG[NUM_SENSORS] = {0};

bool pzemOk[NUM_PZEM] = {false};   // almeno una lettura energia valida dall'avvio

// Sensori attivi (configurabili da CONFIG, salvati in flash)
bool sensorEnabled[NUM_PZEM] = {true, true, true, true, true, true};
// Sensore appena riattivato: allinea lo storico alla prima lettura valida
bool needRebase[NUM_PZEM] = {false};

float historyPower[NUM_SENSORS][HISTORY_POINTS];
uint16_t historyIndex = 0;

long lastSavedDay = -1;

float enelImportKWh = 0;
float enelExportKWh = 0;

bool fsOk = false;

unsigned long wifiLostSince = 0;     // 0 = WiFi connesso
unsigned long lastWifiCheck = 0;

// Origine dell'ora: 0 = non sincronizzata, 1 = NTP, 2 = browser
volatile uint8_t timeSource = 0;

char sensorName[NUM_SENSORS][20] = {
  "Consumo 1",
  "Consumo 2",
  "Consumo 3",
  "Consumo 4",
  "Consumo 5",
  "Fotovoltaico",
  "Rete ENEL"
};

/*
 * Record giornaliero: fotografia dei contatori al primo
 * campione valido del giorno (ora locale).
 * Tipi a dimensione fissa -> il formato in flash non cambia
 * aggiornando il core ESP32 (time_t e' passato da 32 a 64 bit).
 */
struct DayStats {
  uint32_t day;                   // timestamp snapshot (0 = record vuoto)
  float energy[NUM_SENSORS];      // contatori kWh dei PZEM (indice 6 = netto ENEL)
  float enelImp;                  // contatore prelievo ENEL kWh
  float enelExp;                  // contatore immissione ENEL kWh
};

DayStats dailyStats[DAYS_HISTORY];
uint8_t dailyIndex = 0;           // prossimo slot da scrivere

/* Energia di un giorno (differenza tra due record) */
struct DayRow {
  time_t date;
  float e[NUM_PZEM];              // kWh per sensore PZEM
  float prel;                     // kWh prelievo ENEL
  float imm;                      // kWh immissione ENEL
  bool partial;                   // true = giorno in corso
};

char pageTitle[40] = "Monitoraggio Elettrico";
char pageFooter[60] = "EnergyLogger B050";


/* ================== UTILITY ================== */

// Per inserire testo dentro stringhe JavaScript '...'
String jsEsc(const char* s) {
  String r = s;
  r.replace("\\", "\\\\");
  r.replace("'", "\\'");
  r.replace("<", "\\x3c");
  return r;
}

// Per inserire testo in HTML / attributi value='...'
String htmlEsc(const char* s) {
  String r = s;
  r.replace("&", "&amp;");
  r.replace("<", "&lt;");
  r.replace(">", "&gt;");
  r.replace("'", "&#39;");
  r.replace("\"", "&quot;");
  return r;
}

// Numero con virgola decimale (Excel in italiano)
String csvNum(float v, int dec) {
  String s = String(v, dec);
  s.replace('.', ',');
  return s;
}

// Copia un testo in un buffer di 'size' byte senza spezzare
// le lettere accentate (caratteri UTF-8 multi-byte)
String utf8Trunc(const String& src, size_t maxBytes) {
  if (src.length() <= maxBytes) return src;
  size_t cut = maxBytes;
  // arretra finche' il byte successivo e' un byte di continuazione (10xxxxxx)
  while (cut > 0 && (((uint8_t)src[cut]) & 0xC0) == 0x80) cut--;
  return src.substring(0, cut);
}

void copyText(char* dst, size_t size, const String& src) {
  String t = utf8Trunc(src, size - 1);
  strncpy(dst, t.c_str(), size - 1);
  dst[size - 1] = 0;
}

bool timeValid() {
  return time(nullptr) > 1600000000;   // dopo settembre 2020 = NTP sincronizzato
}

// Numero progressivo del giorno (data locale), indipendente dall'ora legale
long localDayNum(time_t t) {
  struct tm a;
  localtime_r(&t, &a);
  int y = a.tm_year + 1900;
  int m = a.tm_mon + 1;
  int d = a.tm_mday;
  y -= (m <= 2);
  long era = (y >= 0 ? y : y - 399) / 400;
  unsigned yoe = (unsigned)(y - era * 400);
  unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (long)doe - 719468;
}

float posDelta(float from, float to) {
  float d = to - from;
  return d > 0 ? d : 0;
}

// Sensore attivo? (il sensore virtuale ENEL e' sempre attivo)
bool isActive(int i) {
  return (i >= NUM_PZEM) ? true : sensorEnabled[i];
}

bool fvActive() {
  return sensorEnabled[5];
}


/* ================== SENSOR NAMES ================== */
void loadSensorNames() {
  prefs.begin("sensors", false);
  for (int i = 0; i < NUM_PZEM; i++) {
    String key = "s" + String(i);
    if (!prefs.isKey(key.c_str())) continue;      // nome non salvato: resta il default
    String name = prefs.getString(key.c_str(), sensorName[i]);
    copyText(sensorName[i], sizeof(sensorName[i]), name);
  }
  for (int i = 0; i < NUM_PZEM; i++) {
    String key = "en" + String(i);
    if (prefs.isKey(key.c_str())) sensorEnabled[i] = prefs.getBool(key.c_str(), true);
  }
  prefs.end();
}

/* ================== CALCOLI ================== */
float consumoTotale() {
  float s = 0;
  for (int i = 0; i < 5; i++) if (isActive(i)) s += powerW[i];
  return s;
}

float energiaConsumi() {
  float s = 0;
  for (int i = 0; i < 5; i++) if (isActive(i)) s += energyKWh[i];
  return s;
}

// Tutti i sensori ATTIVI hanno risposto almeno una volta
bool allPzemValid() {
  for (int i = 0; i < NUM_PZEM; i++) if (isActive(i) && !pzemOk[i]) return false;
  return true;
}

void computeVirtualENEL() {
  static unsigned long lastMs = 0;
  unsigned long now = millis();

  // Bilancio istantaneo: consumi - produzione FV
  powerW[VIRTUAL_ENEL] = consumoTotale() - (fvActive() ? powerW[5] : 0);

  // Integrazione sul tempo REALE trascorso tra due letture
  if (lastMs != 0) {
    float deltaH = (float)(now - lastMs) / 3600000.0f;
    if (deltaH > 0.1f) deltaH = 0.1f;          // protezione (max 6 minuti)
    float p = powerW[VIRTUAL_ENEL];
    if (p > 0) enelImportKWh += (p / 1000.0f) * deltaH;
    else       enelExportKWh += (-p / 1000.0f) * deltaH;
  }
  lastMs = now;

  energyKWh[VIRTUAL_ENEL] = enelImportKWh - enelExportKWh;  // netto
}


/* ================== STORICO GIORNALIERO: ACCESSO ================== */

// Numero di record validi (sono sempre contigui, terminano in dailyIndex-1)
int numRecords() {
  int n = 0;
  for (int i = 0; i < DAYS_HISTORY; i++) if (dailyStats[i].day != 0) n++;
  return n;
}

// k = 0 record piu' vecchio ... n-1 piu' recente
DayStats& recAt(int k, int n) {
  int idx = ((int)dailyIndex - n + k + 2 * DAYS_HISTORY) % DAYS_HISTORY;
  return dailyStats[idx];
}

DayStats liveSnapshot() {
  DayStats d;
  d.day = (uint32_t)time(nullptr);
  for (int i = 0; i < NUM_SENSORS; i++) d.energy[i] = energyKWh[i];
  d.enelImp = enelImportKWh;
  d.enelExp = enelExportKWh;
  return d;
}

// Energia del giorno k: dal record k al record k+1 (o ai contatori attuali per l'ultimo)
bool getDayRow(int k, int n, DayRow &r) {
  if (k < 0 || k >= n) return false;
  const DayStats &s = recAt(k, n);
  DayStats e = (k + 1 < n) ? recAt(k + 1, n) : liveSnapshot();
  r.date = (time_t)s.day;
  r.partial = (k + 1 >= n);
  for (int i = 0; i < NUM_PZEM; i++) r.e[i] = posDelta(s.energy[i], e.energy[i]);
  r.prel = posDelta(s.enelImp, e.enelImp);
  r.imm  = posDelta(s.enelExp, e.enelExp);
  return true;
}

float rowConsumi(const DayRow &r) {
  float s = 0;
  for (int i = 0; i < 5; i++) if (isActive(i)) s += r.e[i];
  return s;
}

float rowProduzione(const DayRow &r) {
  return fvActive() ? r.e[5] : 0;
}

// Somma degli ultimi 'days' giorni di calendario (oggi incluso)
void periodTotals(int days, DayRow &tot) {
  memset(&tot, 0, sizeof(tot));
  int n = numRecords();
  bool tv = timeValid();
  long todayNum = tv ? localDayNum(time(nullptr)) : 0;

  for (int k = 0; k < n; k++) {
    DayRow r;
    getDayRow(k, n, r);
    if (tv) {
      if (todayNum - localDayNum(r.date) >= days) continue;
    } else {
      if (k < n - days) continue;
    }
    for (int i = 0; i < NUM_PZEM; i++) tot.e[i] += r.e[i];
    tot.prel += r.prel;
    tot.imm  += r.imm;
  }
}


/* ================== LETTURA PZEM ================== */
void saveFlash();   // definita piu' avanti

void readPZEM() {
  digitalWrite(LedESP, HIGH);
  bool rebased = false;
  for (int i = 0; i < NUM_PZEM; i++) {
    // Sensore disattivato: non interrogato, valori istantanei a zero
    if (!sensorEnabled[i]) {
      powerW[i] = voltageV[i] = currentA[i] = frequencyHZ[i] = pfG[i] = 0;
      continue;
    }

    float p = pzem[i].power();
    float e = pzem[i].energy();
    float v = pzem[i].voltage();
    float a = pzem[i].current();
    float f = pzem[i].frequency();
    float pf = pzem[i].pf();

    if (!isnan(p)) powerW[i] = p;
    if (!isnan(e)) { energyKWh[i] = e; pzemOk[i] = true; }
    if (!isnan(v)) voltageV[i] = v;
    if (!isnan(a)) currentA[i] = a;
    if (!isnan(f)) frequencyHZ[i] = f;
    if (!isnan(pf)) pfG[i] = pf;

    // Sensore appena riattivato: lo storico riparte dal valore attuale
    if (needRebase[i] && !isnan(e)) {
      for (int d = 0; d < DAYS_HISTORY; d++) {
        if (dailyStats[d].day != 0) dailyStats[d].energy[i] = e;
      }
      needRebase[i] = false;
      rebased = true;
    }
    delay(50);
  }
  if (rebased) saveFlash();

  computeVirtualENEL();

  digitalWrite(LedESP, LOW);
}


/* =========== STORICO POTENZA 24h =============== */

void storeHistory() {
  for (int s = 0; s < NUM_SENSORS; s++) {
    historyPower[s][historyIndex] = powerW[s];
  }
  historyIndex = (historyIndex + 1) % HISTORY_POINTS;
}

void saveHistoryFile() {
  if (!fsOk) return;
  File f = LittleFS.open(HIST_FILE, "w");
  if (!f) { Serial.println("✗ Errore apertura " HIST_FILE); return; }
  f.write((const uint8_t*)&historyIndex, sizeof(historyIndex));
  f.write((const uint8_t*)historyPower, sizeof(historyPower));
  f.close();
}

void loadHistoryFile() {
  if (!fsOk) return;
  File f = LittleFS.open(HIST_FILE, "r");
  if (!f) return;
  if (f.size() == sizeof(historyIndex) + sizeof(historyPower)) {
    f.read((uint8_t*)&historyIndex, sizeof(historyIndex));
    f.read((uint8_t*)historyPower, sizeof(historyPower));
    historyIndex %= HISTORY_POINTS;
  }
  f.close();
}


/* =============== Persistenza Flash ============== */
void saveFlash() {
  prefs.begin("history", false);
  size_t w = prefs.putBytes("daily2", dailyStats, sizeof(dailyStats));
  prefs.putUChar("daily_idx", dailyIndex);
  prefs.putFloat("enel_imp", enelImportKWh);
  prefs.putFloat("enel_exp", enelExportKWh);
  prefs.end();

  if (w != sizeof(dailyStats)) {
    Serial.println("✗ ERRORE: storico giornaliero NON salvato in NVS!");
  }

  saveHistoryFile();
}

/*
 * Converte i record del vecchio formato (B043 e precedenti).
 * Vecchio struct: { time_t day; float energy[7]; }
 *  - core 2.x: time_t 32 bit -> 32 byte per record
 *  - core 3.x: time_t 64 bit -> 40 byte per record (con padding)
 */
bool migrateOldDaily(const uint8_t* buf, size_t len) {
  size_t recSize;
  bool t64;
  if (len == (size_t)DAYS_HISTORY * 32)      { recSize = 32; t64 = false; }
  else if (len == (size_t)DAYS_HISTORY * 40) { recSize = 40; t64 = true;  }
  else return false;

  for (int i = 0; i < DAYS_HISTORY; i++) {
    const uint8_t* p = buf + i * recSize;
    uint32_t day;
    memcpy(&day, p, 4);                       // little-endian: i 4 byte bassi
    const uint8_t* pe = p + (t64 ? 8 : 4);
    dailyStats[i].day = day;
    memcpy(dailyStats[i].energy, pe, sizeof(float) * NUM_SENSORS);
    dailyStats[i].energy[VIRTUAL_ENEL] = 0;
    dailyStats[i].enelImp = 0;
    dailyStats[i].enelExp = 0;
  }
  return true;
}

void loadFlash() {
  memset(dailyStats, 0, sizeof(dailyStats));
  memset(historyPower, 0, sizeof(historyPower));

  bool migrated = false;
  prefs.begin("history", false);

  // --- Storico giornaliero (nuovo formato) ---
  if (prefs.isKey("daily2") && prefs.getBytesLength("daily2") == sizeof(dailyStats)) {
    prefs.getBytes("daily2", dailyStats, sizeof(dailyStats));
    dailyIndex = prefs.getUChar("daily_idx", 0) % DAYS_HISTORY;
  }
  // --- Migrazione dal vecchio formato ---
  else if (prefs.isKey("daily")) {
    size_t len = prefs.getBytesLength("daily");
    uint8_t* buf = (uint8_t*)malloc(len);
    if (buf) {
      prefs.getBytes("daily", buf, len);
      if (migrateOldDaily(buf, len)) {
        dailyIndex = prefs.getUChar("daily_idx", 0) % DAYS_HISTORY;
        migrated = true;
        Serial.println("✓ Storico giornaliero migrato dal vecchio formato");
      }
      free(buf);
    }
  }

  enelImportKWh = prefs.getFloat("enel_imp", 0);
  enelExportKWh = prefs.getFloat("enel_exp", 0);

  // --- Storico 24h: recupero dal vecchio NVS (una sola volta) ---
  bool histFromNvs = false;
  if (prefs.isKey("hist") && prefs.getBytesLength("hist") == sizeof(historyPower)) {
    prefs.getBytes("hist", historyPower, sizeof(historyPower));
    historyIndex = prefs.getUInt("hist_idx", 0) % HISTORY_POINTS;
    histFromNvs = true;
  }

  // --- Pulizia chiavi vecchie: libera ~10 KB di NVS ---
  if (prefs.isKey("hist"))     prefs.remove("hist");
  if (prefs.isKey("hist_idx")) prefs.remove("hist_idx");
  if (prefs.isKey("month"))    prefs.remove("month");
  if (prefs.isKey("daily"))    prefs.remove("daily");

  prefs.end();

  if (!histFromNvs) loadHistoryFile();

  if (migrated || histFromNvs) saveFlash();   // riscrive nel nuovo formato
}


/* =============== Salvataggio dati Giornalieri ============== */
void checkDailyStats() {
  // Fotografia solo con contatori validi (max 10 minuti di attesa dopo l'avvio,
  // poi si procede comunque, ad es. se un PZEM e' guasto/scollegato)
  if (!allPzemValid() && millis() < 600000UL) return;
  if (!timeValid()) return;

  long today = localDayNum(time(nullptr));

  // Dopo un riavvio: se oggi c'e' gia' un record, non crearne un altro
  if (lastSavedDay == -1) {
    int n = numRecords();
    if (n > 0 && localDayNum((time_t)recAt(n - 1, n).day) == today) {
      lastSavedDay = today;
      return;
    }
  }

  if (today == lastSavedDay) return;
  lastSavedDay = today;

  dailyStats[dailyIndex] = liveSnapshot();
  dailyIndex = (dailyIndex + 1) % DAYS_HISTORY;
  saveFlash();

  Serial.println("✓ Nuovo record giornaliero salvato");
}



void loadPageTexts() {
  prefs.begin("ui", false);
  if (prefs.isKey("title")) {
    String t = prefs.getString("title", pageTitle);
    copyText(pageTitle, sizeof(pageTitle), t);
  }
  if (prefs.isKey("footer")) {
    String f = prefs.getString("footer", pageFooter);
    copyText(pageFooter, sizeof(pageFooter), f);
  }
  prefs.end();
}



/* ================== WEB ================== */

// Chiamata dal sistema quando l'ora viene sincronizzata via NTP
// (NB: le funzioni vanno definite DOPO le struct, per i prototipi automatici dell'IDE)
void onNtpSync(struct timeval *tv) { timeSource = 1; }

// Riga con data/ora e stato della sincronizzazione
String clockHtml() {
  if (!timeValid()) {
    return "<div style='text-align:center; background:#fee2e2; color:#991b1b; padding:8px; border-radius:8px; margin-bottom:12px; font-size:0.85em;'>"
           "⚠ Ora non sincronizzata (NTP non raggiungibile): lo storico non viene registrato</div>";
  }
  time_t now = time(nullptr);
  struct tm t;
  localtime_r(&now, &t);
  char b[24];
  strftime(b, sizeof(b), "%d/%m/%Y %H:%M", &t);
  String s = "<div style='text-align:center; color:#718096; font-size:0.8em; margin:-8px 0 12px;'>🕒 " + String(b);
  if (timeSource == 2) s += " <span style='color:#b45309'>(ora presa dal browser: NTP non raggiungibile)</span>";
  s += "</div>";
  return s;
}

// Se l'ora non arriva da NTP, la pagina invia all'ESP32 l'ora del dispositivo che la apre
String timeFallbackScript() {
  if (timeSource == 1) return "";
  return "<script>fetch('/settime?t='+Math.floor(Date.now()/1000)).catch(function(){});</script>";
}


void handleSetTime() {
  if (timeSource == 1) {                    // NTP attivo: ha la precedenza
    server.send(200, "text/plain", "NTP");
    return;
  }
  long long t = atoll(server.arg("t").c_str());
  if (t < SETTIME_MIN || t > SETTIME_MAX) {
    server.send(400, "text/plain", "Ora non valida");
    return;
  }
  long long now = (long long)time(nullptr);
  if (!timeValid() || llabs(now - t) > 120) {   // aggiorna se assente o scarto > 2 minuti
    struct timeval tv;
    tv.tv_sec = (time_t)t;
    tv.tv_usec = 0;
    settimeofday(&tv, nullptr);
    timeSource = 2;
    Serial.println("✓ Ora impostata dal browser");
  }
  server.send(200, "text/plain", "OK");
}

void handleRoot() {
  server.sendHeader("Location", "/datalogger");
  server.send(302);
}

void handleDatalogger() {
  // Valori di OGGI per le card riepilogo
  DayRow oggi;
  periodTotals(1, oggi);
  float oCons = rowConsumi(oggi);
  float oProd = rowProduzione(oggi);
  float oAuto = (oProd > 0) ? constrain((oProd - oggi.imm) / oProd * 100.0f, 0.0f, 100.0f) : 0;

  String html = "<!DOCTYPE html><html><head>";
  html += "<meta charset='utf-8'><meta name='viewport' content='width=device-width, initial-scale=1.0'>";
  html += "<style>";
  // Stili Base
  html += "body{font-family:'Segoe UI',sans-serif; background:#f4f7f9; margin:0; padding:10px; color:#333;}";
  html += "h2{text-align:center; color:#005A9C; margin:15px 0; font-weight:600;}";
  html += ".container{max-width:1100px; margin:auto;}";

  // Tabella con Colonna Sticky
  html += ".table-container{background:white; border-radius:12px; box-shadow:0 4px 15px rgba(0,0,0,0.05); overflow-x:auto; margin-bottom:20px;}";
  html += "table{width:100%; border-collapse:separate; border-spacing:0; min-width:500px;}";

  html += "th{background:#f8f9fa; color:#4a5568; font-size:0.7em; padding:8px 5px; border-bottom:2px solid #edf2f7; position:sticky; top:0; z-index:10;}";
  html += "td{padding:8px 5px; text-align:center; border-bottom:1px solid #f0f4f8; font-size:0.85em; height:40px;}";

  html += "td:first-child, th:first-child {";
  html += "  position: sticky; left: 0; background: white; z-index: 5; border-right: 2px solid #edf2f7;";
  html += "  width: 75px; min-width: 75px; max-width: 75px; text-align: left; padding-left: 5px; font-size: 0.8em;";
  html += "  white-space: normal; line-height: 1.2; word-wrap: break-word;";
  html += "}";
  html += "tr:nth-child(even) td:first-child { background: #fafafa; }";

  html += ".badge{padding:3px 8px; border-radius:4px; font-weight:bold; display:inline-block; font-size:0.9em;}";
  html += ".badge-p{background:#eef2ff; color:#3730a3;}";
  html += ".badge-e{background:#f0fdf4; color:#166534;}";
  html += ".badge-prelievo{background:#fee2e2; color:#991b1b;}";
  html += ".badge-immissione{background:#dcfce7; color:#166534;}";

  html += ".row-fv td{background-color: rgba(240, 255, 244, 0.7);}";
  html += ".row-enel td{background-color: rgba(255, 250, 250, 0.7);}";

  html += ".nav-menu{display:grid; grid-template-columns: repeat(auto-fit, minmax(140px, 1fr)); gap:8px;}";
  html += ".btn{display:block; padding:12px 5px; text-align:center; text-decoration:none; border-radius:8px; font-weight:600; font-size:0.8em; transition:all 0.2s;}";
  html += ".btn-primary{background:#005A9C; color:white;}";
  html += ".btn-secondary{background:#5bc0de; color:white;}";
  html += ".summary{display:grid; grid-template-columns:repeat(auto-fit,minmax(120px,1fr)); gap:10px; margin-bottom:15px;}";
  html += ".card{background:white; border-radius:12px; padding:12px; text-align:center; box-shadow:0 4px 12px rgba(0,0,0,0.05);}";
  html += ".card h4{margin:0; font-size:0.75em; color:#718096;}";
  html += ".card span{font-size:1.2em; font-weight:700; display:block; margin-top:4px;}";
  html += ".c-cons{color:#1e40af;}";
  html += ".c-fv{color:#166534;}";
  html += ".c-imp{color:#991b1b;}";
  html += ".c-exp{color:#166534;}";
  html += ".c-auto{color:#92400e;}";

  html += "</style><meta http-equiv='refresh' content='15'></head><body>";

  html += "<div class='container'><h2>" + htmlEsc(pageTitle) + "</h2>";
  html += clockHtml();

  html += "<div class='summary'>";
  html += "<div class='card'><h4>Consumi oggi</h4>"
          "<span class='c-cons'>" + String(oCons, 1) + " kWh</span></div>";
  if (fvActive()) {
    html += "<div class='card'><h4>Produzione FV oggi</h4>"
            "<span class='c-fv'>" + String(oProd, 1) + " kWh</span></div>";
  }
  html += "<div class='card'><h4>Prelievo ENEL oggi</h4>"
          "<span class='c-imp'>" + String(oggi.prel, 1) + " kWh</span></div>";
  if (fvActive()) {
    html += "<div class='card'><h4>Immissione ENEL oggi</h4>"
            "<span class='c-exp'>" + String(oggi.imm, 1) + " kWh</span></div>";
    html += "<div class='card'><h4>Autoconsumo oggi</h4>"
            "<span class='c-auto'>" + String(oAuto, 0) + " %</span></div>";
  }
  html += "</div>";


  html += "<div class='table-container'><table>";
  html += "<thead><tr><th>Sensori</th><th>Watt</th><th>kWh</th><th>V/Hz</th><th>A/PF</th></tr></thead><tbody>";

  for (int i = 0; i < NUM_SENSORS; i++) {
    if (!isActive(i)) continue;
    String rowClass = (i == 5) ? "row-fv" : (i == 6) ? "row-enel" : "";
    html += "<tr class='" + rowClass + "'>";

    html += "<td>";
    if (i == 5) html += "☀️ "; else if (i == 6) html += "🔌 "; else html += "🏠 ";
    html += htmlEsc(sensorName[i]) + "</td>";

    // POTENZA
    html += "<td>";
    if (i == 6) {
      String bCls = (powerW[i] >= 0) ? "badge-prelievo" : "badge-immissione";
      html += "<span class='badge " + bCls + "'>" + String(fabsf(powerW[i]), 0) + "</span>";
    } else {
      html += "<span class='badge badge-p'>" + String(powerW[i], 0) + "</span>";
    }
    html += "</td>";

    // ENERGIA (contatori totali)
    html += "<td>";
    if (i == 6) {
      html += "<span style='color:#c53030; font-size:0.8em;'>Imp: " + String(enelImportKWh, 2) + "</span><br>";
      html += "<span style='color:#2f855a; font-size:0.8em;'>Exp: " + String(enelExportKWh, 2) + "</span>";
    } else {
      html += "<span class='badge badge-e'>" + String(energyKWh[i], 2) + "</span>";
    }
    html += "</td>";

    // DATI TECNICI
    if (i < NUM_PZEM) {
      html += "<td style='color:#718096'>" + String(voltageV[i], 0) + "V<br><small>" + String(frequencyHZ[i], 0) + "Hz</small></td>";
      html += "<td style='color:#718096'>" + String(currentA[i], 2) + "A<br><small>PF" + String(pfG[i], 2) + "</small></td>";
    } else {
      html += "<td>—</td><td>—</td>";
    }
    html += "</tr>";
  }

  html += "</tbody></table></div>";

  html += "<div class='nav-menu'>";
  html += "<a class='btn btn-primary' href='/graphs'>📊 GRAFICI</a>";
  html += "<a class='btn btn-primary' href='/stats'>📈 STATISTICHE</a>";
  html += "<a class='btn btn-secondary' href='/export'>⬇ CSV</a>";
  html += "<a class='btn btn-secondary' href='/export_adv'>⬇ CSV Avanzato</a>";
  html += "<a class='btn btn-secondary' href='/export_monthly'>⬇ CSV Mensile</a>";
  html += "<a class='btn btn-secondary' href='/settings'>⚙ CONFIG</a>";
  html += "<a class='btn btn-secondary' href='/maintenance'>🛠 MANUT.</a>";
  html += "<a class='btn btn-secondary' href='/resetwifi'>📡 WIFI</a>";
  html += "</div>";

  html += "<p style='text-align:center; font-size:0.6em; color:#a0aec0; margin-top:20px;'>" + htmlEsc(pageFooter) + "</p>";

  html += "</div>" + timeFallbackScript() + "</body></html>";

  server.send(200, "text/html", html);
}



String statRow(const char* label, float v, bool last = false) {
  String s = "<div class='stat-row'";
  if (last) s += " style='border:none;'";
  s += "><span class='stat-label'>";
  s += label;
  s += "</span><span class='stat-value'>" + String(v, 2) + " kWh</span></div>";
  return s;
}

void handleStats() {
  DayRow t1, t7, t30;
  periodTotals(1, t1);
  periodTotals(7, t7);
  periodTotals(30, t30);

  String html = "<!DOCTYPE html><html><head>";
  html += "<meta charset='utf-8'><meta name='viewport' content='width=device-width, initial-scale=1.0'>";
  html += "<style>";
  html += "body{font-family:'Segoe UI',Roboto,sans-serif; background-color:#f0f2f5; margin:0; padding:20px; color:#333;}";
  html += "h2{text-align:center; color:#1a73e8; margin-bottom:10px; font-weight:300; font-size:2em;}";
  html += ".info{text-align:center; color:#888; font-size:0.85em; margin-bottom:25px;}";
  html += ".container{max-width:1000px; margin:auto;}";
  html += ".stats-grid{display:grid; grid-template-columns: repeat(auto-fit, minmax(300px, 1fr)); gap:20px;}";
  html += ".card{background:white; border-radius:12px; box-shadow:0 4px 12px rgba(0,0,0,0.08); padding:20px; transition:transform 0.2s;}";
  html += ".card:hover{transform:translateY(-5px);}";
  html += ".card-header{border-bottom:2px solid #f0f2f5; margin-bottom:15px; padding-bottom:10px; display:flex; justify-content:space-between; align-items:center;}";
  html += ".sensor-name{font-weight:bold; font-size:1.2em; color:#005A9C;}";
  html += ".fv-theme{border-top:5px solid #4caf50;} .consumi-theme{border-top:5px solid #005A9C;} .enel-theme{border-top:5px solid #f44336;}";
  html += ".stat-row{display:flex; justify-content:space-between; padding:8px 0; border-bottom:1px solid #f9f9f9;}";
  html += ".stat-label{color:#666; font-size:0.9em;}";
  html += ".stat-value{font-family:'Courier New',monospace; font-weight:bold; color:#222;}";
  html += ".btn-back{display:block; width:260px; margin:20px auto; text-align:center; background:#1a73e8; color:white; padding:12px; text-decoration:none; border-radius:30px; box-shadow:0 4px 10px rgba(26,115,232,0.3); font-weight:bold;}";
  html += ".btn-back:hover{background:#1557b0;}";
  html += "@media (max-width:600px){.stats-grid{grid-template-columns: 1fr;}}";
  html += "</style></head><body>";

  html += "<div class='container'>";
  html += "<h2>📊 Statistiche Energetiche</h2>";
  html += "<div class='info'>Giorni in archivio: " + String(numRecords()) + " / " + String(DAYS_HISTORY) + "</div>";
  html += clockHtml();
  html += "<div class='stats-grid'>";

  for (int s = 0; s < NUM_SENSORS; s++) {
    if (!isActive(s)) continue;
    String theme = "consumi-theme";
    if (s == 5) theme = "fv-theme";
    if (s == 6) theme = "enel-theme";

    html += "<div class='card " + theme + "'>";
    html += "<div class='card-header'><span class='sensor-name'>" + htmlEsc(sensorName[s]) + "</span>";
    if (s == 5) html += "☀️"; else if (s == 6) html += "🔌"; else html += "🏠";
    html += "</div>";

    if (s < NUM_PZEM) {
      html += statRow("Oggi", t1.e[s]);
      html += statRow("Ultimi 7 giorni", t7.e[s]);
      html += statRow("Ultimi 30 giorni", t30.e[s], true);
    } else {
      bool fv = fvActive();
      html += statRow("Prelievo oggi", t1.prel);
      if (fv) html += statRow("Immissione oggi", t1.imm);
      html += statRow("Prelievo 7 giorni", t7.prel);
      if (fv) html += statRow("Immissione 7 giorni", t7.imm);
      html += statRow("Prelievo 30 giorni", t30.prel, !fv);
      if (fv) html += statRow("Immissione 30 giorni", t30.imm, true);
    }
    html += "</div>";
  }
  html += "</div>";

  html += "<a href='/statsGraph' class='btn-back'>📊 VISUALIZZA GRAFICO STORICO</a>";
  html += "<a href='/datalogger' class='btn-back'>⬅ TORNA AL MONITORAGGIO</a>";
  html += "</div>" + timeFallbackScript() + "</body></html>";

  server.send(200, "text/html", html);
}




void handleStatsGraph() {
  int n = numRecords();
  int first = (n > 30) ? n - 30 : 0;

  String html = R"rawliteral(<!DOCTYPE html><html><head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1.0">
<title>Andamento Giornaliero</title>
<script src="https://cdn.jsdelivr.net/npm/chart.js"></script>
<style>
body{font-family:Arial;background:#f4f7f9;padding:10px}
canvas{background:#fff;border-radius:8px;padding:10px}
</style>
</head><body>
<h2>Energia giornaliera – ultimi 30 giorni (kWh)</h2>
<canvas id="chart"></canvas>
<br><a href="/stats">⬅ Torna alle statistiche</a>
<script>
)rawliteral";

  // Etichette e dati costruiti nello STESSO ciclo -> sempre allineati
  String labels = "const labels=[";
  String ds[NUM_PZEM + 2];
  for (int i = 0; i < NUM_PZEM + 2; i++) ds[i] = "";

  for (int k = first; k < n; k++) {
    DayRow r;
    getDayRow(k, n, r);
    struct tm t;
    localtime_r(&r.date, &t);
    char buf[12];
    strftime(buf, sizeof(buf), "%d/%m", &t);
    labels += "'" + String(buf) + (r.partial ? "*" : "") + "',";
    for (int i = 0; i < NUM_PZEM; i++) ds[i] += String(r.e[i], 2) + ",";
    ds[NUM_PZEM]     += String(r.prel, 2) + ",";
    ds[NUM_PZEM + 1] += String(r.imm, 2) + ",";
  }
  labels += "];\n";
  html += labels;

  html += "const datasets=[";
  for (int i = 0; i < NUM_PZEM; i++) {
    if (!isActive(i)) continue;
    html += "{label:'" + jsEsc(sensorName[i]) + "',data:[" + ds[i] + "],fill:false},";
  }
  html += "{label:'Prelievo ENEL',data:[" + ds[NUM_PZEM] + "],fill:false,borderDash:[5,5]},";
  if (fvActive())
    html += "{label:'Immissione ENEL',data:[" + ds[NUM_PZEM + 1] + "],fill:false,borderDash:[5,5]},";
  html += "];\n";

  html += R"rawliteral(
new Chart(document.getElementById('chart'), {
  type: 'line',
  data: {labels: labels, datasets: datasets},
  options: {
    responsive:true,
    interaction:{mode:'index',intersect:false},
    scales:{y:{beginAtZero:true}}
  }
});
</script>
<p style="font-size:0.8em;color:#888">* = giorno in corso</p>
</body></html>
)rawliteral";

  server.send(200, "text/html", html);
}


/* CSV base: letture dei contatori ad inizio giornata */
void handleExportCSV() {
  String csv = "Data;Ora";
  for (int s = 0; s < NUM_PZEM; s++) {
    if (isActive(s)) csv += ";" + String(sensorName[s]);
  }
  csv += ";Contatore Prelievo ENEL";
  if (fvActive()) csv += ";Contatore Immissione ENEL";
  csv += "\n";

  int n = numRecords();
  for (int k = 0; k < n; k++) {
    const DayStats &d = recAt(k, n);
    time_t tt = (time_t)d.day;
    struct tm t;
    localtime_r(&tt, &t);

    char buf[24];
    strftime(buf, sizeof(buf), "%Y-%m-%d;%H:%M", &t);
    csv += String(buf);

    for (int s = 0; s < NUM_PZEM; s++) {
      if (isActive(s)) csv += ";" + csvNum(d.energy[s], 3);
    }
    csv += ";" + csvNum(d.enelImp, 3);
    if (fvActive()) csv += ";" + csvNum(d.enelExp, 3);
    csv += "\n";
  }

  server.sendHeader("Content-Disposition", "attachment; filename=energia.csv");
  server.send(200, "text/csv; charset=utf-8", csv);
}




/* ================== SETTINGS ================== */
void handleSettings() {
  String html = "<!DOCTYPE html><html><head>";
  html += "<meta charset='utf-8'><meta name='viewport' content='width=device-width, initial-scale=1.0'>";
  html += "<style>";
  html += "body{font-family:'Segoe UI',sans-serif; background:#f4f7f9; margin:0; padding:15px; color:#333;}";
  html += ".container{max-width:550px; margin:auto;}";
  html += "h2{text-align:center; color:#005A9C; margin-bottom:20px;}";
  html += ".settings-card{background:white; border-radius:15px; padding:25px; box-shadow:0 4px 15px rgba(0,0,0,0.05); margin-bottom:20px;}";
  html += ".input-group{margin-bottom:18px;}";
  html += "label{display:block; margin-bottom:6px; font-size:0.8em; color:#4a5568; font-weight:600;}";
  html += "input[type='text'], input[type='password']{width:100%; padding:12px; border:2px solid #edf2f7; border-radius:10px; font-size:0.95em; box-sizing:border-box; transition:0.2s;}";
  html += "input:focus{border-color:#005A9C; outline:none; background:#fcfdff;}";
  html += ".chk{display:flex; align-items:center; gap:8px; margin-top:8px; font-size:0.85em; color:#4a5568; font-weight:normal; cursor:pointer;}";
  html += ".chk input{width:18px; height:18px;}";
  html += ".pwd-section{background:#fff8e1; padding:15px; border-radius:10px; border:1px solid #ffe082; margin-bottom:25px;}";
  html += ".btn-save{width:100%; padding:15px; background:#005A9C; color:white; border:none; border-radius:10px; cursor:pointer; font-weight:bold; font-size:1em; transition:0.2s;}";
  html += ".btn-save:hover{background:#004070; transform:translateY(-1px);}";
  html += ".btn-back{display:block; width:100%; text-align:center; padding:12px; background:white; color:#5bc0de; border:2px solid #5bc0de; text-decoration:none; border-radius:10px; font-weight:bold; box-sizing:border-box; margin-top:15px;}";
  html += "</style></head><body>";

  html += "<div class='container'><h2>⚙️ Configurazione Sensori</h2>";

  html += "<div class='settings-card'>";
  html += "<form method='POST' action='/settingsSave'>";

  html += "<div class='pwd-section'>";
  html += "<label>PASSWORD AMMINISTRATORE</label>";
  html += "<input type='password' name='pwd' placeholder='Richiesta per salvare' required>";
  html += "</div>";

  html += "<div class='input-group'>";
  html += "<label>Titolo pagina Monitoraggio</label>";
  html += "<input type='text' name='title' value='" + htmlEsc(pageTitle) + "' maxlength='39'>";
  html += "</div>";

  html += "<div class='input-group'>";
  html += "<label>Testo piè pagina</label>";
  html += "<input type='text' name='footer' value='" + htmlEsc(pageFooter) + "' maxlength='59'>";
  html += "</div>";

  for (int i = 0; i < NUM_PZEM; i++) {
    html += "<div class='input-group'>";
    html += "<label>CANALE " + String(i + 1) + " (Indirizzo 0x0" + String(i + 1) + ")</label>";
    html += "<input type='text' name='s" + String(i) + "' value='" + htmlEsc(sensorName[i]) + "' maxlength='19'>";
    html += "<label class='chk'><input type='checkbox' name='en" + String(i) + "' value='1'" +
            String(sensorEnabled[i] ? " checked" : "") + "> Sensore attivo" +
            String(i == 5 ? " (fotovoltaico)" : "") + "</label>";
    html += "</div>";
  }

  html += "<button type='submit' class='btn-save'>💾 SALVA CONFIGURAZIONE</button>";
  html += "</form>";
  html += "<a href='/datalogger' class='btn-back'>⬅ ANNULLA</a>";
  html += "</div>";

  /* ===== RETE ===== */
  String ntp = (timeSource == 1) ? "sincronizzata (NTP)" : (timeSource == 2) ? "presa dal browser (NTP non raggiungibile)" : "NON sincronizzata";
  html += "<h2>🌐 Rete</h2>";
  html += "<div class='settings-card'>";
  html += "<p style='font-size:0.85em; color:#4a5568; margin-top:0;'>WiFi: <b>" + htmlEsc(WiFi.SSID().c_str()) + "</b><br>Ora: <b>" + ntp + "</b></p>";
  html += "<p style='font-size:0.8em; color:#991b1b;'>Gateway e DNS devono essere quelli del router, altrimenti l'ESP32 non raggiunge Internet e l'ora (NTP) non si sincronizza. "
          "Dopo il salvataggio l'ESP32 si riavvia. Un IP sbagliato rende la pagina irraggiungibile: in quel caso serve il cavo USB.</p>";
  html += "<form method='POST' action='/netSave'>";
  html += "<div class='pwd-section'><label>PASSWORD AMMINISTRATORE</label>";
  html += "<input type='password' name='pwd' placeholder='Richiesta per salvare' required></div>";
  html += "<div class='input-group'><label>Indirizzo IP</label><input type='text' name='ip' value='" + WiFi.localIP().toString() + "'></div>";
  html += "<div class='input-group'><label>Gateway (router)</label><input type='text' name='gw' value='" + WiFi.gatewayIP().toString() + "'></div>";
  html += "<div class='input-group'><label>Subnet mask</label><input type='text' name='sn' value='" + WiFi.subnetMask().toString() + "'></div>";
  html += "<div class='input-group'><label>DNS</label><input type='text' name='dns' value='" + WiFi.dnsIP().toString() + "'></div>";
  html += "<button type='submit' class='btn-save'>💾 SALVA RETE E RIAVVIA</button>";
  html += "</form></div>";

  html += "</div></body></html>";

  server.send(200, "text/html", html);
}



void handleSettingsSave() {
  if (!server.hasArg("pwd") || server.arg("pwd") != RESET_PASSWORD) {
    server.send(403, "text/plain", "Password errata");
    return;
  }

  prefs.begin("ui", false);

  if (server.hasArg("title")) {
    String t = server.arg("title");
    t.trim();
    if (t.length() > 0) {                          // titolo vuoto: resta il precedente
      t = utf8Trunc(t, sizeof(pageTitle) - 1);
      prefs.putString("title", t);
      copyText(pageTitle, sizeof(pageTitle), t);
    }
  }

  if (server.hasArg("footer")) {                   // il piè di pagina puo' essere vuoto
    String f = server.arg("footer");
    f.trim();
    f = utf8Trunc(f, sizeof(pageFooter) - 1);
    prefs.putString("footer", f);
    copyText(pageFooter, sizeof(pageFooter), f);
  }

  prefs.end();

  prefs.begin("sensors", false);
  for (int i = 0; i < NUM_PZEM; i++) {
    String key = "s" + String(i);
    if (server.hasArg(key.c_str())) {
      String val = server.arg(key.c_str());
      val.trim();
      if (val.length() > 0) {                      // nome vuoto: resta il precedente
        val = utf8Trunc(val, sizeof(sensorName[i]) - 1);
        prefs.putString(key.c_str(), val);
        copyText(sensorName[i], sizeof(sensorName[i]), val);
      }
    }

    // Checkbox: presente solo se spuntata
    bool en = server.hasArg(("en" + String(i)).c_str());
    if (en != sensorEnabled[i]) {
      sensorEnabled[i] = en;
      prefs.putBool(("en" + String(i)).c_str(), en);
      if (en) {
        needRebase[i] = true;      // allinea lo storico alla prima lettura valida
        pzemOk[i] = false;
      }
    }
  }
  prefs.end();

  server.sendHeader("Location", "/settings");
  server.send(303);
}



/* ================== RESET ================== */
void handleResetPZEM() {
  if (!server.hasArg("pwd") || server.arg("pwd") != RESET_PASSWORD) {
    server.send(403, "text/plain", "Password errata");
    return;
  }
  int id = server.arg("id").toInt();
  if (id < 0 || id >= NUM_PZEM || !sensorEnabled[id]) {
    server.send(400, "text/plain", "ID non valido o sensore disattivato");
    return;
  }

  // Valore del contatore subito prima dell'azzeramento
  float before = pzem[id].energy();
  if (isnan(before)) before = energyKWh[id];

  if (!pzem[id].resetEnergy()) {
    server.send(500, "text/plain", "Reset PZEM fallito (nessuna risposta dal sensore)");
    return;
  }

  // Trasla tutti i record dello storico: le differenze giornaliere restano
  // corrette e il giorno in corso non diventa negativo
  for (int i = 0; i < DAYS_HISTORY; i++) {
    if (dailyStats[i].day != 0) dailyStats[i].energy[id] -= before;
  }
  energyKWh[id] = 0;
  saveFlash();

  server.sendHeader("Location", "/datalogger");
  server.send(303);
}

/* Azzera lo storico: record giornalieri + grafico 24h (+ contatori ENEL opzionale).
   I contatori dei PZEM NON vengono toccati. */
void handleResetHistory() {
  if (!server.hasArg("pwd") || server.arg("pwd") != RESET_PASSWORD) {
    server.send(403, "text/plain", "Password errata");
    return;
  }

  memset(dailyStats, 0, sizeof(dailyStats));
  dailyIndex = 0;
  lastSavedDay = -1;                 // alla prossima lettura crea il nuovo record di oggi

  memset(historyPower, 0, sizeof(historyPower));
  historyIndex = 0;

  if (server.hasArg("enel")) {
    enelImportKWh = 0;
    enelExportKWh = 0;
    energyKWh[VIRTUAL_ENEL] = 0;
  }

  saveFlash();
  Serial.println("✓ Storico azzerato da pagina Manutenzione");

  checkDailyStats();                 // nuovo punto di partenza subito (se ora e PZEM sono validi)

  server.sendHeader("Location", "/stats");
  server.send(303);
}

void saveNetworkConfig(String ip, String gw, String sn, String dns);   // definita piu' avanti

void handleNetSave() {
  if (!server.hasArg("pwd") || server.arg("pwd") != RESET_PASSWORD) {
    server.send(403, "text/plain", "Password errata");
    return;
  }
  IPAddress a, b, c, d;
  if (!a.fromString(server.arg("ip")) || !b.fromString(server.arg("gw")) ||
      !c.fromString(server.arg("sn")) || !d.fromString(server.arg("dns"))) {
    server.send(400, "text/plain", "Indirizzo non valido");
    return;
  }
  saveNetworkConfig(server.arg("ip"), server.arg("gw"), server.arg("sn"), server.arg("dns"));
  saveFlash();

  String ip = server.arg("ip");
  String html = "<!DOCTYPE html><html><head><meta charset='utf-8'>"
                "<meta http-equiv='refresh' content='15;url=http://" + ip + "/datalogger'></head>"
                "<body style='font-family:sans-serif; text-align:center; padding-top:50px;'>"
                "<h2>Riavvio in corso...</h2><p>Nuovo indirizzo: <a href='http://" + ip + "/datalogger'>http://" + ip + "</a></p></body></html>";
  server.send(200, "text/html", html);
  delay(1000);
  ESP.restart();
}

void handleResetWiFi() {
  String html = "<!DOCTYPE html><html><head>";
  html += "<meta charset='utf-8'><meta name='viewport' content='width=device-width, initial-scale=1.0'>";
  html += "<style>";
  html += "body{font-family:'Segoe UI',sans-serif; background:#f0f2f5; display:flex; align-items:center; height:100vh; margin:0;}";
  html += ".card{max-width:400px; margin:auto; background:white; padding:40px; border-radius:20px; box-shadow:0 10px 25px rgba(0,0,0,0.2); text-align:center;}";
  html += ".warning-icon{font-size:50px; margin-bottom:10px;}";
  html += "h2{color:#333; margin-bottom:10px;}";
  html += "p{color:#666; font-size:0.9em; margin-bottom:25px;}";
  html += "input[type='password']{width:100%; padding:12px; margin-bottom:20px; border:1px solid #ddd; border-radius:10px; box-sizing:border-box;}";
  html += ".btn-danger{width:100%; padding:15px; background:#d93025; color:white; border:none; border-radius:10px; cursor:pointer; font-weight:bold; font-size:1em;}";
  html += ".btn-danger:hover{background:#a50e0e;}";
  html += "</style></head><body>";

  html += "<div class='card'><div class='warning-icon'>📡</div>";
  html += "<h2>Reset WiFi</h2>";
  html += "<p>Questa azione cancellerà le credenziali WiFi salvate. L'ESP32 tornerà in modalità Access Point.</p>";

  html += "<form method='POST' action='/resetwifiConfirm'>";
  html += "<input type='password' name='pwd' placeholder='Password di conferma' required>";
  html += "<button type='submit' class='btn-danger'>CONFERMA RESET WIFI</button>";
  html += "</form>";

  html += "<a href='/datalogger' style='display:block; margin-top:20px; color:#999; text-decoration:none;'>Annulla</a>";
  html += "</div></body></html>";

  server.send(200, "text/html", html);
}

void handleResetWiFiConfirm() {
  if (!server.hasArg("pwd") || server.arg("pwd") != RESET_PASSWORD) {
    server.send(403, "text/plain", "Password errata");
    return;
  }
  String html = "<!DOCTYPE html><html><head><meta charset='utf-8'>"
                "<meta name='viewport' content='width=device-width, initial-scale=1.0'></head>"
                "<body style='font-family:sans-serif; text-align:center; padding:40px 15px;'>"
                "<h2>📡 Reset WiFi eseguito</h2>"
                "<p>L'ESP32 si sta riavviando in modalità Access Point.</p>"
                "<p>Collegati alla rete WiFi <b>EnergyLogger</b> e apri <b>http://192.168.4.1</b> "
                "per inserire la nuova rete (il portale resta attivo 3 minuti).</p>"
                "</body></html>";
  server.send(200, "text/html", html);
  delay(1000);          // lascia il tempo di inviare la pagina

  saveFlash();          // non perdere i dati prima del riavvio
  wm.resetSettings();
  ESP.restart();
}


void handleGraphs() {
  String html = "<!DOCTYPE html><html><head>";
  html += "<meta charset='utf-8'><meta name='viewport' content='width=device-width, initial-scale=1.0'>";
  html += "<script src='https://cdn.jsdelivr.net/npm/chart.js'></script>";
  html += "<style>";
  html += "body{font-family:'Segoe UI',sans-serif; background:#f4f7f9; margin:0; padding:15px;}";
  html += ".container{max-width:1000px; margin:auto; background:white; padding:20px; border-radius:15px; box-shadow:0 4px 15px rgba(0,0,0,0.05);}";
  html += "h2{text-align:center; color:#005A9C; margin-bottom:10px;}";
  html += ".chart-box{position:relative; margin-bottom:40px; border-bottom:1px solid #eee; padding-bottom:20px;}";
  html += ".donut-container{max-width:400px; margin:auto;}";
  html += ".btn-back{display:block; width:200px; margin:20px auto; text-align:center; padding:12px; background:#005A9C; color:white; text-decoration:none; border-radius:8px; font-weight:bold;}";
  html += "</style></head><body>";

  html += "<div class='container'>";

  html += "<div class='chart-box'><h2>📈 Potenza nelle 24h (W)</h2>";
  html += "<canvas id='lineChart'></canvas></div>";

  html += "<div class='chart-box' style='border:none;'><h2>📊 Suddivisione Consumi Attuali</h2>";
  html += "<div class='donut-container'><canvas id='donutChart'></canvas></div></div>";

  html += "<a href='/datalogger' class='btn-back'>⬅ TORNA AL MONITOR</a></div>";

  html += "<script>";

  // --- LINE CHART ---
  const char* colors[] = {"#3182ce", "#63b3ed", "#4fd1c5", "#f6ad55", "#b794f4", "#48bb78", "#e53e3e"};
  html += "const lineLabels = [";
  for (int i = 0; i < HISTORY_POINTS; i++) {
    if (i % 24 == 0) html += "'-" + String(24 - (i / 12)) + "h'"; else html += "''";
    if (i < HISTORY_POINTS - 1) html += ",";
  }
  html += "];";

  html += "new Chart(document.getElementById('lineChart'), { type: 'line', data: { labels: lineLabels, datasets: [";
  for (int s = 0; s < NUM_SENSORS; s++) {
    if (!isActive(s)) continue;
    html += "{ label: '" + jsEsc(sensorName[s]) + "', data: [";
    for (int i = 0; i < HISTORY_POINTS; i++) {
      int idx = (historyIndex + i) % HISTORY_POINTS;
      html += String(historyPower[s][idx], 1) + ",";
    }
    html += "], borderColor: '" + String(colors[s]) + "', tension: 0.4, pointRadius: 0, borderWidth: " + String(s == 6 ? 3 : 2) + " },";
  }
  html += "]}, options: { responsive: true, plugins: { legend: { position: 'bottom' } } } });";

  // --- DONUT CHART ---
  html += "new Chart(document.getElementById('donutChart'), { type: 'doughnut', data: { ";
  html += "labels: [";
  for (int i = 0; i < 5; i++) if (isActive(i)) html += "'" + jsEsc(sensorName[i]) + "',";
  html += "], datasets: [{ data: [";
  for (int i = 0; i < 5; i++) if (isActive(i)) html += String(powerW[i], 1) + ",";
  html += "], backgroundColor: [";
  for (int i = 0; i < 5; i++) if (isActive(i)) html += "'" + String(colors[i]) + "',";
  html += "] }]";
  html += "}, options: { responsive: true, plugins: { legend: { position: 'bottom' }, tooltip: { callbacks: { label: (item) => item.label + ': ' + item.raw + ' W' } } } } });";

  html += "</script></body></html>";
  server.send(200, "text/html", html);
}



void handleMaintenance() {
  String html = "<!DOCTYPE html><html><head>";
  html += "<meta charset='utf-8'><meta name='viewport' content='width=device-width, initial-scale=1.0'>";
  html += "<style>";
  html += "body{font-family:'Segoe UI',sans-serif; background:#f4f7f9; margin:0; padding:15px; color:#333;}";
  html += ".container{max-width:600px; margin:auto;}";
  html += "h2{text-align:center; color:#d93025; margin-bottom:20px;}";
  html += ".maint-card{background:white; border-radius:15px; padding:20px; box-shadow:0 4px 15px rgba(0,0,0,0.05); margin-bottom:20px;}";
  html += ".maint-row{display:flex; justify-content:space-between; align-items:center; padding:15px 0; border-bottom:1px solid #f0f4f8;}";
  html += ".maint-row:last-child{border:none;}";
  html += ".sensor-info{display:flex; flex-direction:column; gap:4px;}";
  html += ".sensor-name{font-weight:bold; color:#2d3748; font-size:1em;}";
  html += ".energy-val{font-size:0.85em; color:#718096; background:#f8f9fa; padding:2px 8px; border-radius:4px; display:inline-block;}";
  html += ".pwd-box{margin-bottom:25px; text-align:center;}";
  html += "input[type='password']{width:100%; padding:14px; border:2px solid #edf2f7; border-radius:10px; font-size:1em; box-sizing:border-box; text-align:center;}";
  html += "input[type='password']:focus{border-color:#d93025; outline:none;}";
  html += ".btn-reset{background:#d93025; color:white; border:none; padding:12px 18px; border-radius:8px; cursor:pointer; font-weight:bold; font-size:0.85em; transition:0.2s;}";
  html += ".btn-reset:hover{background:#a50e0e; transform:scale(1.05);}";
  html += ".btn-back{display:block; width:100%; text-align:center; padding:15px; background:white; color:#4a5568; border:2px solid #e2e8f0; text-decoration:none; border-radius:10px; font-weight:bold; box-sizing:border-box;}";
  html += "</style></head><body>";

  html += "<div class='container'><h2>🛠 Manutenzione</h2>";

  html += "<div class='maint-card'>";
  html += "<form method='POST' action='/resetpzem'>";

  html += "<div class='pwd-box'>";
  html += "<label style='display:block; margin-bottom:8px; font-size:0.8em; color:#666;'>AUTORIZZAZIONE RESET</label>";
  html += "<input type='password' name='pwd' placeholder='Inserisci Password' required>";
  html += "</div>";

  for (int i = 0; i < NUM_PZEM; i++) {
    if (!isActive(i)) continue;
    html += "<div class='maint-row'>";
    html += "<div class='sensor-info'>";
    html += "<span class='sensor-name'>" + htmlEsc(sensorName[i]) + "</span>";
    html += "<div><span class='energy-val'>" + String(energyKWh[i], 3) + " kWh</span></div>";
    html += "</div>";
    html += "<button name='id' value='" + String(i) + "' class='btn-reset'>RESET</button>";
    html += "</div>";
  }

  html += "</form></div>";

  /* ===== AZZERA STORICO ===== */
  html += "<div class='maint-card'>";
  html += "<h3 style='margin-top:0; color:#d93025;'>🗑 Azzera storico</h3>";
  html += "<p style='font-size:0.85em; color:#666;'>Cancella i record giornalieri (" + String(numRecords()) +
          " in memoria) e il grafico 24h. Statistiche e CSV ripartono da oggi. "
          "I contatori dei PZEM non vengono modificati.</p>";
  html += "<form method='POST' action='/resethistory' "
          "onsubmit=\"return confirm('Cancellare definitivamente tutto lo storico?');\">";
  html += "<div class='pwd-box'>";
  html += "<input type='password' name='pwd' placeholder='Inserisci Password' required>";
  html += "</div>";
  html += "<label style='display:block; margin-bottom:15px; font-size:0.9em;'>"
          "<input type='checkbox' name='enel' value='1'> Azzera anche i contatori Prelievo/Immissione ENEL</label>";
  html += "<button type='submit' class='btn-reset' style='width:100%;'>AZZERA STORICO</button>";
  html += "</form></div>";

  html += "<a href='/datalogger' class='btn-back'>⬅ TORNA AL MONITOR</a>";
  html += "</div></body></html>";

  server.send(200, "text/html", html);
}




/* CSV avanzato: energia per giorno, dal piu' vecchio al piu' recente */
void handleExportCSVAdvanced() {
  bool fv = fvActive();
  String csv = "Data;Consumi_kWh";
  if (fv) csv += ";Produzione_FV_kWh";
  csv += ";Prelievo_ENEL_kWh";
  if (fv) csv += ";Immissione_ENEL_kWh;Autoconsumo_%";
  for (int i = 0; i < NUM_PZEM; i++) if (isActive(i)) csv += ";" + String(sensorName[i]) + "_kWh";
  csv += "\n";

  int n = numRecords();
  for (int k = 0; k < n; k++) {
    DayRow r;
    getDayRow(k, n, r);

    struct tm t;
    localtime_r(&r.date, &t);
    char dateBuf[12];
    strftime(dateBuf, sizeof(dateBuf), "%Y-%m-%d", &t);

    float consumi = rowConsumi(r);
    float produzione = rowProduzione(r);
    float autoconsumo = 0;
    if (produzione > 0) {
      autoconsumo = constrain((produzione - r.imm) / produzione * 100.0f, 0.0f, 100.0f);
    }

    csv += String(dateBuf) + (r.partial ? " (in corso)" : "") + ";" + csvNum(consumi, 3);
    if (fv) csv += ";" + csvNum(produzione, 3);
    csv += ";" + csvNum(r.prel, 3);
    if (fv) csv += ";" + csvNum(r.imm, 3) + ";" + csvNum(autoconsumo, 1);
    for (int i = 0; i < NUM_PZEM; i++) if (isActive(i)) csv += ";" + csvNum(r.e[i], 3);
    csv += "\n";
  }

  server.sendHeader("Content-Disposition", "attachment; filename=energia_avanzato.csv");
  server.send(200, "text/csv; charset=utf-8", csv);
}


/* CSV mensile: somma dei giorni per mese (mese in corso incluso) */
void handleExportCSVMonthly() {

  bool fv = fvActive();
  String csv = "Mese;Giorni;Consumi_kWh";
  if (fv) csv += ";Produzione_FV_kWh";
  csv += ";Prelievo_ENEL_kWh";
  if (fv) csv += ";Immissione_ENEL_kWh;Autoconsumo_%";
  csv += "\n";

  int curMonth = -1, curYear = -1, nDays = 0;
  float mConsumi = 0, mProd = 0, mPrel = 0, mImm = 0;

  int n = numRecords();
  for (int k = 0; k <= n; k++) {
    int month = -2, year = -2;
    DayRow r;
    if (k < n) {
      getDayRow(k, n, r);
      struct tm t;
      localtime_r(&r.date, &t);
      month = t.tm_mon;
      year  = t.tm_year + 1900;
    }

    // Cambio mese (o fine dati) -> scrive la riga del mese precedente
    if (curMonth != -1 && (month != curMonth || year != curYear)) {
      float autoc = 0;
      if (mProd > 0) autoc = constrain((mProd - mImm) / mProd * 100.0f, 0.0f, 100.0f);

      char buf[16];
      snprintf(buf, sizeof(buf), "%04d-%02d", curYear, curMonth + 1);

      csv += String(buf) + ";" + String(nDays) + ";" + csvNum(mConsumi, 2);
      if (fv) csv += ";" + csvNum(mProd, 2);
      csv += ";" + csvNum(mPrel, 2);
      if (fv) csv += ";" + csvNum(mImm, 2) + ";" + csvNum(autoc, 1);
      csv += "\n";

      mConsumi = mProd = mPrel = mImm = 0;
      nDays = 0;
    }
    if (k == n) break;

    mConsumi += rowConsumi(r);
    mProd    += rowProduzione(r);
    mPrel    += r.prel;
    mImm     += r.imm;
    nDays++;

    curMonth = month;
    curYear  = year;
  }

  server.sendHeader("Content-Disposition", "attachment; filename=energia_mensile.csv");
  server.send(200, "text/csv; charset=utf-8", csv);
}

/* Salva parametri di rete in Preferences */
void saveNetworkConfig(String ip, String gw, String sn, String dns) {
  prefs.begin("network", false);
  prefs.putString("ip", ip);
  prefs.putString("gw", gw);
  prefs.putString("sn", sn);
  prefs.putString("dns", dns);
  prefs.putBool("static", true);
  prefs.end();
  Serial.println("✓ Configurazione di rete salvata in flash");
}

/* Carica parametri di rete da Preferences */
bool loadNetworkConfig(String &ip, String &gw, String &sn, String &dns) {
  prefs.begin("network", true);
  bool hasStatic = prefs.getBool("static", false);

  if (hasStatic) {
    ip = prefs.getString("ip", "");
    gw = prefs.getString("gw", "");
    sn = prefs.getString("sn", "");
    dns = prefs.getString("dns", "");
    prefs.end();

    Serial.println("✓ Configurazione di rete caricata da flash:");
    Serial.println("  IP: " + ip);
    Serial.println("  Gateway: " + gw);
    Serial.println("  Subnet: " + sn);
    Serial.println("  DNS: " + dns);
    return true;
  }

  prefs.end();
  return false;
}

/* Callback per salvare i parametri quando WiFiManager completa la configurazione */
void saveConfigCallback() {
  Serial.println("✓ Configurazione WiFi salvata, parametri di rete verranno salvati...");
}

/* ================== SETUP ================== */
void setup() {
  Serial.begin(115200);
  pinMode(LedESP, OUTPUT);
  digitalWrite(LedESP, HIGH);
  PZEMSerial1.begin(9600, SERIAL_8N1, PZEM1_RX, PZEM1_TX);
  PZEMSerial2.begin(9600, SERIAL_8N1, PZEM2_RX, PZEM2_TX);

  // LittleFS sulla partizione "spiffs" (schema partizioni Default 4MB)
  fsOk = LittleFS.begin(true);
  if (!fsOk) Serial.println("✗ LittleFS non disponibile: storico 24h non persistente");

  loadSensorNames();
  loadPageTexts();
  loadFlash();
  Serial.println("Record giornalieri in memoria: " + String(numRecords()));

  // Ora locale italiana (CET/CEST) invece di UTC
  configTzTime(TZ_ITALIA, "pool.ntp.org", "time.google.com");
  sntp_set_time_sync_notification_cb(onNtpSync);


  // ========== GESTIONE IP STATICO CON PERSISTENZA ==========

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(false);
  WiFi.persistent(false);

  String saved_ip = "";
  String saved_gw = "";
  String saved_sn = "";
  String saved_dns = "";

  bool hasConfig = loadNetworkConfig(saved_ip, saved_gw, saved_sn, saved_dns);

  String ip_to_use = hasConfig ? saved_ip : "192.168.1.100";
  String gw_to_use = hasConfig ? saved_gw : "192.168.1.1";
  String sn_to_use = hasConfig ? saved_sn : "255.255.255.0";
  String dns_to_use = hasConfig ? saved_dns : "192.168.1.1";

  wm.setConfigPortalTimeout(180);
  wm.setConnectTimeout(20);
  wm.setConfigPortalBlocking(true);
  wm.setSaveConfigCallback(saveConfigCallback);
  wm.setWiFiAutoReconnect(false);
  wm.setBreakAfterConfig(true);

  IPAddress _ip, _gw, _sn, _dns;
  if (_ip.fromString(ip_to_use) &&
      _gw.fromString(gw_to_use) &&
      _sn.fromString(sn_to_use)) {

    _dns.fromString(dns_to_use);
    wm.setSTAStaticIPConfig(_ip, _gw, _sn, _dns);

    if (hasConfig) {
      Serial.println("✓ IP statico applicato dalla configurazione salvata");
    } else {
      Serial.println("ℹ IP statico di default impostato (modificabile nel portale)");
    }
  }

  Serial.println("Avvio WiFiManager...");
  bool wifiConnected = wm.autoConnect("EnergyLogger");

  if (!wifiConnected) {
    Serial.println("✗ Connessione WiFi fallita dopo timeout");
    Serial.println("Il portale è rimasto attivo per 3 minuti ma nessuna configurazione");
    Serial.println("Riavvio tra 10 secondi...");
    delay(10000);
    ESP.restart();
  }

  String new_ip = WiFi.localIP().toString();
  String new_gw = WiFi.gatewayIP().toString();
  String new_sn = WiFi.subnetMask().toString();
  String new_dns = WiFi.dnsIP().toString();

  if (!hasConfig || new_ip != saved_ip || new_gw != saved_gw ||
      new_sn != saved_sn || new_dns != saved_dns) {
    saveNetworkConfig(new_ip, new_gw, new_sn, new_dns);
  }

  Serial.println("========================================");
  Serial.println("✓ WiFi connesso con successo!");
  Serial.print("  SSID: ");
  Serial.println(WiFi.SSID());
  Serial.print("  IP Locale: ");
  Serial.println(WiFi.localIP());
  Serial.print("  Gateway: ");
  Serial.println(WiFi.gatewayIP());
  Serial.print("  Subnet: ");
  Serial.println(WiFi.subnetMask());
  Serial.print("  DNS: ");
  Serial.println(WiFi.dnsIP());
  Serial.println("========================================");

  // Avvio completato: da qui in poi riconnessione automatica se il router cade
  // (durante l'avvio resta disattivata per non interferire con WiFiManager)
  WiFi.setAutoReconnect(true);

  // ========== FINE GESTIONE WIFI ==========


  server.on("/", handleRoot);
  server.on("/datalogger", handleDatalogger);
  server.on("/settings", handleSettings);
  server.on("/settingsSave", HTTP_POST, handleSettingsSave);
  server.on("/resetpzem", HTTP_POST, handleResetPZEM);
  server.on("/resethistory", HTTP_POST, handleResetHistory);
  server.on("/resetwifi", handleResetWiFi);
  server.on("/resetwifiConfirm", HTTP_POST, handleResetWiFiConfirm);
  server.on("/graphs", handleGraphs);
  server.on("/maintenance", handleMaintenance);
  server.on("/stats", handleStats);
  server.on("/statsGraph", handleStatsGraph);
  server.on("/export", handleExportCSV);
  server.on("/export_adv", handleExportCSVAdvanced);
  server.on("/export_monthly", handleExportCSVMonthly);
  server.on("/settime", handleSetTime);
  server.on("/netSave", HTTP_POST, handleNetSave);

  server.begin();
  Serial.println("Sistema avviato");

  digitalWrite(LedESP, LOW);
}


/* ================== LOOP ================== */
/* Controllo WiFi: riconnessione e riavvio di sicurezza */
void checkWiFi() {
  if (millis() - lastWifiCheck < WIFI_CHECK_INTERVAL) return;
  lastWifiCheck = millis();

  if (WiFi.status() == WL_CONNECTED) {
    if (wifiLostSince != 0) {
      Serial.println("✓ WiFi riconnesso");
      wifiLostSince = 0;
    }
    return;
  }

  if (wifiLostSince == 0) {
    wifiLostSince = millis();
    if (wifiLostSince == 0) wifiLostSince = 1;
    Serial.println("✗ WiFi perso, tentativo di riconnessione...");
  }

  WiFi.reconnect();

  if (millis() - wifiLostSince > WIFI_RESTART_AFTER) {
    Serial.println("✗ WiFi assente da 30 minuti: riavvio");
    saveFlash();
    delay(200);
    ESP.restart();
  }
}

void loop() {
  server.handleClient();
  checkWiFi();

  if (millis() - lastRead >= READ_INTERVAL) {
    lastRead = millis();
    readPZEM();
    checkDailyStats();
  }
  if (millis() - lastHistory >= HISTORY_INTERVAL) {
    lastHistory = millis();
    storeHistory();
  }

  if (millis() - lastFlashSave > FLASH_SAVE_INTERVAL) {
    lastFlashSave = millis();
    saveFlash();
  }
  delay(50);
}
