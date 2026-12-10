# ESP32 EnergyLogger (firmware B050)

Logger energetico basato su **ESP32** e fino a **6 misuratori PZEM-004T v3** per monitorare i consumi di casa e la produzione del fotovoltaico, con pagina web integrata. Nessuna app, nessun cloud.

## Funzioni

- Potenza (W), energia (kWh), tensione, corrente, frequenza e fattore di potenza per ogni sensore, aggiornati ogni 30 secondi
- Sensore virtuale **"Rete ENEL"** (prelievo / immissione) calcolato da consumi e fotovoltaico
- Statistiche oggi / 7 / 30 giorni (storico fino a 40 giorni, salvato su LittleFS)
- Grafici: potenza nelle ultime 24 ore, ripartizione dei consumi, energia giorno per giorno
- Esportazione dei dati in 3 file CSV (compatibili con Excel / LibreOffice in italiano)
- Configurazione da browser (nomi sensori, sensori attivi, titolo pagina, rete) protetta da password
- Manutenzione: azzeramento dei contatori PZEM e dello storico
- Ora via NTP con ora del browser come riserva; riconnessione WiFi automatica
- Aggiornamento solo via cavo USB (OTA rimosso)

## Hardware

- ESP32 DevKit V1 (DOIT), flash 4 MB
- Fino a 6 × PZEM-004T v3.0 (Modbus-RTU, 9600 baud), 3 per ciascuno dei due bus UART
- Alimentazione 230 V con alimentatore switching (es. HiLink) e filtro anti-rumore

| Pin ESP32 | Funzione | PZEM |
|-----------|----------|------|
| 16 | RX UART1 | 0x01, 0x02, 0x03 |
| 17 | TX UART1 | 0x01, 0x02, 0x03 |
| 27 | RX UART2 | 0x04, 0x05, 0x06 |
| 26 | TX UART2 | 0x04, 0x05, 0x06 |
| 2  | LED integrato | – |

Ogni PZEM deve avere un indirizzo Modbus diverso (0x01 – 0x06). Il canale 6 è sempre il **fotovoltaico**, i canali 1-5 sono consumi. Lo schema dei collegamenti è in [`docs/Schema_Collegamenti.pdf`](docs/Schema_Collegamenti.pdf) (sorgente editabile: `.odp`).

## Installazione

Ambiente con cui il firmware è stato compilato e provato:

| Componente | Versione |
|------------|----------|
| Arduino IDE | 1.8.19 |
| Core ESP32 per Arduino | 3.3.12 |
| WiFiManager (tzapu) | 2.0.17 |
| PZEM004Tv30 | 1.2.1 |

Impostazioni della scheda (menu *Strumenti*):

- **Scheda**: DOIT ESP32 DEVKIT V1, schema partizioni predefinito con area per LittleFS
- **Flash Frequency**: 40 MHz
- **Upload Speed**: 115200 (a 921600 il caricamento può fallire)
- **Core Debug Level**: Nessuno
- **Erase All Flash Before Sketch Upload**: Disabled (altrimenti si cancellano WiFi, rete, nomi e storico)

Passaggi:

1. Installa le librerie *WiFiManager* e *PZEM004Tv30* dal Library Manager.
2. Apri `MonitoraggioEnergetico_B050/MonitoraggioEnergetico_B050.ino`.
3. **Cambia la password amministratore** (vedi sotto).
4. Carica lo sketch via USB.
5. Al primo avvio collegati alla rete WiFi **EnergyLogger** e configura la tua rete dal portale (indirizzo `192.168.4.1`).

## ⚠️ Password amministratore

Il codice usa una password **predefinita e pubblica**:

```cpp
#define RESET_PASSWORD "admin1234"
```

La password serve per salvare configurazioni, fare reset e cambiare la rete. **Sostituiscila con una password personalizzata prima di installare il dispositivo** e non pubblicare mai la tua password reale su GitHub. Il portale WiFi "EnergyLogger" è aperto e la comunicazione con la pagina non è cifrata (HTTP): usa il Logger solo su una rete locale fidata.

## Documentazione

- [`docs/Manuale_Logger_Energetico_B050.pdf`](docs/Manuale_Logger_Energetico_B050.pdf): manuale completo (installazione, uso, descrizione del codice). Sorgente editabile: `.odt`
- [`docs/Schema_Collegamenti.pdf`](docs/Schema_Collegamenti.pdf): schema dei collegamenti. Sorgente editabile: `.odp`

## Struttura del repository

```
.
├── MonitoraggioEnergetico_B050/
│   └── MonitoraggioEnergetico_B050.ino   # firmware (Arduino IDE)
├── docs/
│   ├── Manuale_Logger_Energetico_B050.odt / .pdf
│   └── Schema_Collegamenti.odp / .pdf
├── LICENSE
└── README.md
```

## Licenza

Distribuito con licenza [MIT](LICENSE). Codice originale: Giuseppe Mian.
