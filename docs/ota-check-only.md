# OTA API v1 na SEN66

Výchozí prostředí `esp32-c3-devkitm-1` sestaví firmware s klientem OFF. Servisní prostředí `esp32-c3-devkitm-1-check-only` po spárování jedné stanice pravidelně ověřuje nabídky ze serveru `https://ota.myslenka.net:8443`. Platnou nabídku zapíše do USB diagnostiky. Instalace zůstává ruční přes původní webové rozhraní.

## Sestavení pilotu

1. Použijte ESP32-C3 se SEN66 na stabilním externím napájení. Profil nemá vstup pro měření napájení ani baterie. V registraci proto ponechte minimální napětí prázdné.
2. Uložte důvěryhodný PEM certifikát do `.pio/ota.myslenka.net.crt`. Používejte kořenovou CA serveru získanou od jeho správce. Dodaný soubor s dvanáctihodinovým koncovým certifikátem Caddy je omezený na tento konkrétní certifikát a jeho platnost. Po výměně certifikátu serveru bude s tímto souborem třeba pilot znovu sestavit. Klient ověřuje důvěru, DNS jméno a platnost certifikátů vůči UTC.
3. Pro každý obraz rezervujte vyšší unikátní kladný build v rámci produktu. Výchozí laboratorní hodnota je 101. Pro další obraz nastavte ve svém prostředí `SEN66_OTA_BUILD` například na 102 (`$env:SEN66_OTA_BUILD = '102'` v PowerShellu, `export SEN66_OTA_BUILD=102` v POSIX shellu). Hodnota patří k vydání a není tajemstvím.
4. Sestavte a zvlášť archivujte aplikační BIN s revizí, prostředím a buildem. Třetí příkaz vypíše velikost, SHA-256 a verzi z ESP app descriptoru pro registraci vydání.

```sh
pio run -e esp32-c3-devkitm-1-check-only
pio run -e esp32-c3-devkitm-1-check-only -t size
python scripts/ota_usb.py artifact .pio/build/esp32-c3-devkitm-1-check-only/firmware.bin
```

Hodnoty profilu registrace i vydání musí přesně odpovídat firmwaru.

| Pole | Hodnota |
| --- | --- |
| `product` | `sharp-sen66` |
| `hardware_revision` | `c3-devkitm1-v1` |
| `chip` | `esp32c3` |
| `ota_layout` | `ab-c3-v1` |
| `signing_profile` | `lab-check-only` |

## USB konfigurace a ruční obnova

1. Zálohujte konfiguraci a ověřte mapu desky. Na ověřené mapě lze použít `pio run -e esp32-c3-devkitm-1-check-only -t upload --upload-port COM8`. Standardní upload zapisuje také bootloader, tabulku a počáteční `otadata` a startuje z `app0`. Alternativou je původní webová aktualizace přes `firmware.bin`. Pro odlišnou mapu použijte samostatný servisní přechod se zálohou a obnovou. Pro zachování dat vynechte úplné mazání flash a obraz `factory.bin`.
2. Nainstalujte hostitelskou závislost `python -m pip install pyserial`. Zavřete ostatní sériové monitory a použijte nativní USB Serial/JTAG konektor ESP32-C3. Zaregistrujte jednu stanici podle [postupu serveru](https://github.com/MartinDejmal/ota-update-server/blob/main/docs/device-onboarding.md). Jednorázový token vložte do skryté výzvy níže. `set --stdin` čte token z roury ze správce tajemství. Chraňte přístup k USB portu a k fyzické flash, kde je token uložen v NVS.

```sh
python scripts/ota_usb.py --port COM8 set .pio/build/esp32-c3-devkitm-1-check-only/firmware.bin
python scripts/ota_usb.py --port COM8 status
```

USB nástroj otevře explicitní servisní okno na 30 s pro jeden příkaz. Pro `set` a `bind` předá délku a SHA-256 archivovaného BIN. Firmware ověří hash přímo proti shodnému rozsahu bajtů běžícího oddílu a uloží vazbu zvlášť pro každý slot. Po restartu ověří vazbu před prvním check-inem. Diagnostika zobrazí stav bez hodnoty tokenu. Token není součástí webové konfigurace.

- Po **výměně tokenu** na serveru spusťte `set` s právě běžícím BIN.
- Po **změně obrazu přes USB** spusťte `python scripts/ota_usb.py --port COM8 bind CESTA_K_BEZICIMU_FIRMWARE_BIN`. Vazba se ověří i po dalším restartu. Při ručním uploadu z CHECK_ONLY se hash počítá z přijatých bajtů a uloží pro cílový slot po úspěšném `Update.end(true)`. Při startu z OFF nebo při výpadku před dokončením zápisu vazby může být po prvním startu CHECK_ONLY potřeba `bind`.
- Pro **pozastavení klienta** použijte `python scripts/ota_usb.py --port COM8 clear`, který odebere token a zastaví další kontakty. Pro vypnutí celého klienta nahrajte `firmware.bin` sestavený výchozím prostředím `esp32-c3-devkitm-1`. Při servisní obnově přes USB obnovte zálohu odpovídající mapě desky a ověřte Wi-Fi, MQTT a čtení SEN66.

## Ověření pilotu

- Na serveru ověřte DNS z Wi-Fi stanice, `GET /health/ready` a nasazenou etapu 3. Před prvním požadavkem stanice čeká na STA, ověřený obraz a platný UTC získaný přes SNTP. První kontrolu plánuje nejdřív 30 s po startu, další zpravidla po 15 minutách. Chybný token pozastaví kontroly do výměny přes USB. Konflikt 409 nebo 422 pozastaví kontroly do opravy a restartu nebo servisního nastavení. 429 a 503 kontrolu odloží alespoň o hodnotu `Retry-After`.
- Připravte A a B se stejným profilem a vyšším buildem B. Sledujte historii zařízení při běhu A před přiřazením, po přiřazení B a po jeho zrušení. Očekávejte `ota=null`, platnou nabídku B a znovu `ota=null`. Ve všech krocích má dál běžet A a historie má obsahovat pouze kontakty a nabídky.
- Používejte `python scripts/test_ota.py` pro test protokolu s falešným transportem a `python scripts/test_display.py` pro regresní test vykreslování. CI sestavuje oba režimy a pro překlad CHECK_ONLY používá jednorázový certifikát.

Podklady serveru pokrývají [zadání firmware](https://github.com/MartinDejmal/ota-update-server/blob/main/docs/platformio-client.md), [API v1](https://github.com/MartinDejmal/ota-update-server/blob/main/docs/api.md) a [registraci stanice](https://github.com/MartinDejmal/ota-update-server/blob/main/docs/device-onboarding.md).

## Výchozí stav a měření

Výchozí revize byla `22892d3d63700c98f61f521b8756706893df8f48`. Měřilo se přes USB Serial/JTAG na zapnuté sestavě SEN66 s ESP32-C3 rev. 0.4 a 4 MB vestavěné flash, při připojené STA a MQTT. Použité závislosti byly Espressif32 6.13.0, Arduino-ESP32 2.0.17, ESP-IDF 4.4.7, GCC RISC-V 8.4.0 a esptool 4.11.0. Knihovny byly Adafruit GFX 1.12.6, BusIO 1.17.4, SHARP Memory Display 1.1.4, U8g2_for_Adafruit_GFX 1.8.0, PubSubClient 2.8.0, Sensirion SEN66 1.3.1, Sensirion Core 0.7.3 a ArduinoJson 7.4.3.

Vygenerovaná tabulka a tabulka přečtená z flash přes COM8 mají stejné aktivní záznamy. NVS má 20 KiB od `0x9000`, `otadata` 8 KiB od `0xe000` a app sloty 1 310 720 B od `0x10000` a `0x150000`. V době testu bylo v NVS 440 volných položek před změnou a 423 po servisním spárování. Nepodepsaný pilotní BIN má rezervu 89 088 B v každém slotu.

| Sestavení | `firmware.bin` | Statická RAM podle PlatformIO |
| --- | ---: | ---: |
| Výchozí revize | 1 162 560 B | 42 220 B |
| Po změně s OTA OFF | 1 162 688 B | 42 228 B |
| CHECK_ONLY s dodaným certifikátem | 1 221 632 B | 43 404 B |

Krátké porovnání na desce používá dočasnou instrumentaci smyčky bez dalších klientů. Tabulka uvádí pozorovaná minima haldy a maxima časů po zahřátí senzoru. Čas MQTT je doba volání publikace v aplikaci, bez měření doručení do Home Assistant.

| Za běhu STA, MQTT a SEN66 | Výchozí revize | CHECK_ONLY během síťového timeoutu |
| --- | ---: | ---: |
| Volná halda, minimum | 199 604 B | 147 440 B |
| Největší volný blok, minimum | 172 020 B | 129 012 B |
| Nejdelší odstup průchodů smyčkou | 167,0 ms | 167,1 ms |
| Čtení SEN66, maximum | 23,4 ms | 24,1 ms |
| Odstup čtení SEN66, maximum | 2 009 ms | 2 009 ms |
| Volání publikace MQTT, maximum | 108 µs | 107 µs |
| Odstup volání MQTT, maximum | 10 011 ms | 10 011 ms |

Po timeoutu se volná halda vrátila na přibližně 200 kB. Při prvním laboratorním pokusu přetekl zásobník OTA úlohy. Po přesunu bufferu odpovědi na haldu a zvětšení zásobníku proběhl opakovaný test bez tohoto restartu.

Produkční jméno se v testovací síti nepřeložilo. Úspěšný autorizovaný TLS check-in a příjem platné nabídky byly ověřeny na ESP32 proti lokální testovací službě s vlastní CA a náhradou DNS pouze v měřicím sestavení. Při příjmu nabídky byl pozorovaný nejmenší volný blok 112 628 B a nejnižší volná halda 138 004 B. Sekvence bez přiřazení, s nabídkou a po zrušení prošla v testu protokolu s falešným transportem. Registrace a tato sekvence proti produkčnímu serveru ještě čekají na dostupné DNS a registraci stanice. Fyzický přechod STA/AP, odpojení SEN66 a ověření doručení do Home Assistant nebyly součástí tohoto měření.

Na COM8 byl ověřen stav bez tokenu, odmítnutí BIN s jiným hashem, zápis přes USB a obnovení vazby po restartu. Web odmítl soubor pojmenovaný `factory.bin` a při dalším pokusu přijal platný BIN i s druhým souborem ve stejném formuláři. Po ručním restartu klient ověřil vazbu nového slotu bez příkazu `bind` a při chybě DNS zůstaly dostupné MQTT a data SEN66. Webové heslo během tohoto pokusu nebylo zapnuté.

## Předpoklady pro samostatnou část C

Před přidáním instalačního režimu ověřte nasazenou etapu 4, produkční ověřovací klíč a podpis všech povolených cest aktualizace včetně ručního uploadu. Prokažte na konkrétním bootloaderu rollback i při pádu před `setup()`. Arduino-ESP32 2.0.17 může při zapnuté podpoře rollbacku aktivní obraz potvrdit už v `initArduino()`, pokud aplikace potvrzení neodloží. Ověřte bezpečné externí napájení, rezervu flash i pracovní paměti s podepsaným obrazem a odolný zápis pokusů a výsledků. [Inicializace jádra Arduino-ESP32 2.0.17](https://github.com/espressif/arduino-esp32/blob/2.0.17/cores/esp32/esp32-hal-misc.c)
