# OBD2MQTT M2d – diagnostyka długiego uptime (2026-12-18)

## Podstawa i zakres

Repozytorium T-Mus11/obd2mqtt, branch feat/obd-m2d-native-ha-controls (draft PR #6),
commit 5aca55d94e798c4fd5f87c2a970e433442e3bb9a. Porównanie z commitem buildu
b7b2192fb9b45dc88ac3d227c5b8948af0d7ed4a wykazało zmianę jedynie dokumentacji.
Nie mamy odczytanego hasha obrazu z urządzenia. Obserwacja operatora: restart
przywrócił odczyt. To jest silnie zgodne z mechanizmem opisanym niżej, ale nie jest
samodzielnym dowodem wyłącznej przyczyny w sprzęcie.

Źródła: src/poller.cpp (29, 312–523, 881–914, 953, 983, 1063, 1103, 1222),
src/ble_presence.cpp (28, 91, 153), src/config.cpp, src/config.h,
src/main.cpp, src/watchdog.cpp, src/web.cpp. Sprawdzono README i listę drzewa,
brak AGENTS.md. PR #1–#6 pozostają otwarte w chwili audytu.

## Reprodukcja

    python3 test/native/timer_rollover_diagnostic.py

Skrypt pobiera porównania z lokalnych plików źródłowych tego commita, kompiluje
izolowany harness C++11 (g++ 14.2.0, -Wall -Wextra -Werror, UBSan),
i asercjami potwierdza znane awarie oraz testuje model alternatywy.
Nie uruchamia całego Poller::loop, NimBLE, ECU ani MQTT. Jest diagnostyką
bazy (oczekuje odtworzenia błędu), nie bramką akceptacyjną gotowego patcha.

| Przypadek | Oryginał | Minimalny zero guard | Model 64-bit |
|---|---|---|---|
| 2^31−1 ms, brak backoff | OK | OK | OK |
| 2^31 ms, brak backoff | blokada | OK | OK |
| 2^32−1 ms, brak backoff | blokada | OK | OK |
| 2^32 ms, brak backoff | OK | OK | OK |
| 75 dni, brak backoff | blokada | OK | OK |
| 100/365 dni, pojedynczy start | OK | OK | OK |
| Zwykły backoff przez granicę znaku/wrap | OK | OK | OK |
| Prawdziwy deadline równy zero po wrap | OK | przedwczesny retry | OK |
| Stary niezerowy deadline, opóźnienie >= 2^31 ms | blokada | blokada | OK |

Na granicy 2^31 ms (24 dni 20 h 31 min 23,648 s) po włączeniu pollingu
nextConnectTry = 0. Konwersja modularnej różnicy do int32_t daje liczbę
ujemną; pętla nie dochodzi do BLE. To nie jest przepełnienie arytmetyki
signed; problem to interpretacja sentinela oraz brak dezaktywacji terminu.
Po 2^32 ms (49 dni 17 h 2 min 47,296 s) licznik wraca do zera.

- W 64 przypadkach zwykłych terminów retry (8 cykli licznika, granice znaku i wrap,
  4 momenty w każdym przypadku) oryginał, zero guard i model zachowały opóźnienie.
- Symulacja 365 dni, start co 600 s (wyłącznie bramka czasowa retry, bez ECU,
  pozostałych warunków pętli): 52 560 startów. Oryginał zablokował 25 054,
  model 64-bit 0. Nie jest to prognoza liczby utraconych rzeczywistych sesji.
- Minimalny zero guard może przyspieszyć sprawdzanie aż o cały 600 s backoff,
  jeżeli obliczany termin wypada dokładnie na 2^32 ms.
- Przy stale niekasowanym poprzednim niezerowym terminie obie wersje 32-bitowe
  mogą ponownie zablokować odczyty po 2^31 ms od upływu terminu.
- Samo rzutowanie millis() na uint64_t nie naprawia wrap.
- Model 64-bit przeszedł też test zachowania i odtworzenia backoff po sesji
  alternatywnego adaptera.
- Istniejące trzy przenośne testy C++ (ble_presence_state, poll_command_guard,
  obd_adapter_registry) skompilowano i uruchomiono lokalnie: 3/3 PASS.

## Powiązane ryzyka

- BLE presence: zerowy nextScanAt po aktualizacji konfiguracji ma analogiczną
  bramkę signed; odtworzono, dotyczy resetu harmonogramu skanowania lub bardzo
  starego terminu, nie dowodzi że BLE presence przestało działać w incydencie.
- lastPoll/lastOk: znacznik czasu zero jest równocześnie „nigdy”; przy zapisie
  dokładnie na wrap następny odczyt może być przedwczesny, a poprawna próbka
  uznana za nieistniejącą. Po pełnym wrap bez odczytu modularny wiek jest błędny.
  Harness odtwarza przypadki lastPoll i sprawdza model z flagą ważności.
- next_try_s i uptime: pierwsze może pokazywać fałszywy długi backoff przy
  nextConnectTry=0, drugie resetuje się co 49,71 dnia.
- debugUntil i rebootAt: zerowy sentinel może kolidować z deadline równym 0;
  debugUntil niezerowe i wygasłe może po pół obrotu znowu wyglądać na przyszły.
  Wnioski ze statycznego odczytu, bez testu rzeczywistego tasku.
- cfg.retrySec/backoffSec/sleepPollMin oraz p.interval: konwersja sekund/minut
  w 32-bitach nie ma jawnego ograniczenia do bezpiecznego zakresu. Przy migracji
  sprawdzić mnożenie w 64 bitach i walidację limitów konfiguracji.
- Krótkie okresowe timery WiFi, MQTT, BLE command/scan duration i watchdog
  przeważnie używają unsigned elapsed. Nie wymagamy globalnego mechanicznego
  przepisywania typów; zera sentinela i okresy >= wrap wymagają osobnego audytu.

## Rekomendacja następnego etapu

Użyć monotonicznego esp_timer_get_time()/1000 (ms od uruchomienia ESP Timer;
[Espressif ESP-IDF 5.1.5](https://docs.espressif.com/projects/esp-idf/en/v5.1.5/esp32/api-reference/system/esp_timer.html)).
Wspólny typ uint64_t dla deadline retry, odpowiadający mu now, zapisu/odtworzenia
w sesji, next_try_s oraz źródła czasu BLE scan i wieku PID; jawna flaga ważności
dla timestampów próbek. Mnożniki 1000ULL/60000ULL. Nie zmieniać polityki backoff,
minimalnego napięcia, uśpienia, czasu prób ani bezpieczeństwa MQTT. Przy
wielowątkowych polach 64-bitowych zapewnić synchronizację w odczycie/zapisie
(te wartości nie są automatycznie atomowe na ESP32). Ocenić wpływ na heap.
Nie wystarcza „long” ani samo poszerzenie zmiennej z millis().

Alternatywa: jawny aktywny timer 32-bit z modularnym porównaniem, konsumowanie
terminu po upływie, bezpieczne zachowanie przy długiej pauzie i ścisłe limity.
Nie przetestowano pełnej implementacji takiej alternatywy w tym etapie.

Przed wdrożeniem: test regresyjny na faktycznie wywoływanym kodzie (wstrzykiwany
zegar), build esp32dev/esp32s3/esp32c3, test sesji/busy/retry i fizyczny test
ESP32/ECU/HA. Ten PR dodaje wyłącznie wyniki i harness diagnostyczny, bez
zmian firmware, konfiguracji HA, wersji lub OTA. Lokalnie nie było PlatformIO.
Nie włączono diagnostyki w CI, bo test celowo oczekuje starej reprodukcji.
