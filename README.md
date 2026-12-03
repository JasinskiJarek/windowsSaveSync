# PC SaveSync (wersja natywna)

Kopie save'ów z gier na PC na **Google Drive**: automatycznie po zamknięciu gry, z przyciskami do synchronizacji
pojedynczych gier lub wszystkich naraz i z przywracaniem.

Napisana w **C i Win32**, bez .NET. Do HTTPS używa wbudowanego w Windows WinHTTP. Cel: **poniżej 20 MB RAM**.

> ⚠️ **Wersja 0.3, nieprzetestowana.** Kod nie był jeszcze kompilowany. Jeśli GitHub Actions zgłosi błąd kompilacji,
> wklej log, a zostanie poprawiony. Przywracanie przetestuj najpierw na mało ważnej grze.

## Co nowego w 0.3 (to samo co w PS5 SaveSync)

- **Angielski domyślnie** + przełącznik *Language: English / Polski* w oknie (wszystkie okna, komunikaty, powiadomienia i dziennik).
- **Usuń…** obok *Przywróć…*: wybrane kopie gry albo wszystkie z Drive; w tym samym oknie *Usuń z tego PC* (lokalny save;
  podwójne potwierdzenie, jeśli nie ma aktualnej kopii na Drive). Kilka zaznaczonych gier = wszystkie ich kopie naraz.
- **Wysyłanie kawałkami po 16 MB** z wznawianiem: przerwane połączenie nie zaczyna pliku od zera, pasek postępu jest jeden na grę.
- **Usuń duplikaty**: kopie o tej samej nazwie i rozmiarze na Drive (zostaje najnowsza).
- **Miejsce na Drive**: suma kopii i zajętość konta nad listą; kolumna *Na Drive* (liczba kopii i rozmiar); przycisk *Przelicz*.
- **Gry tylko na Drive**: save'y, których nie ma na tym PC, są na liście (☁) i można je przywrócić — folder zostanie odtworzony.
  Filtr *Tylko na Drive*.
- **Sortowanie** (domyślnie po ostatnim zapisie): ostatni zapis / ostatni backup / nazwa / rozmiar / miejsce na Drive; także kliknięciem w nagłówek.
- **Nazwy gier ze sklepu Steam** dla pozycji „Steam game 123456” (przycisk *Nazwy ze Steam* albo prawy klik → *Pobierz nazwę ze Steam*).
  Nazwy są zapamiętywane, więc zostają po odinstalowaniu gry. *Zmień nazwę* z pustym polem przywraca nazwę automatyczną.
- **Tylko zainstalowane gry Steam** (Ustawienia, domyślnie włączone).
- **Opóźnienie startu** 0–60 s (Ustawienia), wpisywane ręcznie.
- **Szczegółowe powiadomienia** (każda gra, ponowienia wysyłania); błędy są zgłaszane zawsze.
- Kontrola wolnego miejsca przed pakowaniem (rozmiar save'a + 1 GB zapasu), komunikat o limicie rozmiaru pokazuje rozmiar i limit.
- Po aktualizacji aplikacja rozpoznaje save'y, które już są na Drive (nie wysyła ich ponownie).

## Zużycie zasobów

| | |
|---|---|
| RAM | szacunkowo **3–8 MB** (faktyczną wartość pokazuje nagłówek okna) |
| CPU w tle | ~0%: raz na 5 s jedno sprawdzenie listy procesów, a ścieżka każdego procesu jest czytana tylko raz |
| Okno schowane | nie odświeża się i oddaje pamięć systemowi |
| Backup | wątek w trybie tła Windows (niski priorytet CPU i dysku). Domyślnie nic nie jest wysyłane, dopóki działa gra |
| Plik .exe | ok. 200–300 KB, bez instalatora i bez dodatkowych bibliotek |

Jak to osiągnięto:

- brak .NET i ciężkich bibliotek; HTTPS i TLS załatwia system (WinHTTP),
- interfejs to natywne kontrolki Windows: okno dialogowe, lista i ikona w zasobniku,
- odświeżanie tylko na zdarzenia, bez stałych timerów,
- *Segment Heap* w manifeście i oddawanie pamięci po każdej większej operacji.

## Gdzie szuka save'ów

| Źródło | Lokalizacja |
|---|---|
| Znane gry | Minecraft, Stardew Valley, Factorio, Elden Ring, DS3, Sekiro, AC VI, Baldur's Gate 3, Divinity OS2, Wiedźmin 2/3, Cyberpunk 2077, GTA V, RDR2, ETS2, ATS, Hades, The Sims 4, Mass Effect LE, Kingdom Come, Hollow Knight, Satisfactory, Palworld |
| Steam Cloud | `Steam\userdata\<konto>\<appid>\remote` (nazwy gier z `appmanifest`) |
| Moje gry | `Dokumenty\My Games\*` |
| Zapisane gry | `%USERPROFILE%\Saved Games\*`, `Dokumenty\Saved Games\*` |
| Wydawcy | `Dokumenty\Rockstar Games`, `Electronic Arts`, `BioWare`, `Paradox Interactive`, `Klei`, `Larian Studios`, `Square Enix`, `CD Projekt Red`, `FromSoftware`, `SEGA`, `Ubisoft`, `Techland`… |
| Unreal Engine | `%LOCALAPPDATA%\<gra>\Saved\SaveGames` |
| Unity | `AppData\LocalLow\<firma>\<gra>` |
| Ubisoft Connect | `Ubisoft Game Launcher\savegames\<konto>\<gra>` |
| Xbox / Game Pass | `%LOCALAPPDATA%\Packages\<gra>\SystemAppData\wgs` |
| Własne | przycisk **Dodaj folder…** |

Przyciski **Zmień nazwę** i **Ukryj** pozwalają uporządkować listę.

## Jak wykrywa zamknięcie gry

Grą jest proces uruchomiony z folderu z grami:

- bibliotek Steam (`steamapps\common`),
- gier Epic (manifesty launchera), GOG i Ubisoft (rejestr),
- `X:\Games`, `X:\XboxGames`, `X:\GOG Games`, `Program Files\EA Games` itp.,
- folderów dopisanych w *Ustawieniach*.

Gdy proces gry się zakończy, aplikacja czeka 5 s, porównuje „odciski” folderów (nazwy, rozmiary i daty plików) i wysyła tylko zmienione.

## Zbudowanie .exe (GitHub Actions)

1. Utwórz repozytorium na GitHubie i wgraj **całą zawartość** folderu, razem z `.github`.
2. Zakładka **Actions** → *Build PC SaveSync*: budowanie ruszy samo (albo kliknij *Run workflow*).
3. Po ok. 2 minutach pobierz artefakt **PcSaveSync** (plik `PcSaveSync.exe` w zipie).

Lokalnie, jeśli masz Visual Studio z C++:

```
cmake -S . -B build -A x64
cmake --build build --config Release
```

## Pierwsze uruchomienie

1. Uruchom `PcSaveSync.exe`. SmartScreen może ostrzec o nieznanym wydawcy: *Więcej informacji → Uruchom mimo to*.
2. **Ustawienia…** → wklej Client ID i Client secret. To ten sam klient OAuth typu *TV i urządzenia z ograniczonym wprowadzaniem* co w PS5 SaveSync.
3. **Połącz z Google Drive**: otworzy się google.com/device, a kod będzie już w schowku.
4. Sprawdź listę gier i kliknij **Synchronizuj zmienione**.
5. Jeśli chcesz, zaznacz w Ustawieniach *Uruchamiaj z Windows*.

Kopie trafiają do folderu **PC SaveSync** na Drive jako `.tar`. Otworzysz je w Windows 11, 7-Zip albo WinRAR.
Zostaje 5 ostatnich kopii każdej gry; liczbę zmienisz w ustawieniach.

## Przywracanie

**Przywróć…** pokazuje listę kopii z datami. Przed nadpisaniem obecny stan jest pakowany do
`%LOCALAPPDATA%\PcSaveSync\safety\`. Gra musi być zamknięta.

Po przywróceniu Steam, Ubisoft lub Xbox mogą zgłosić konflikt z chmurą. Wybierz wtedy wersję **lokalną**.

## Pliki aplikacji

- ustawienia: `%APPDATA%\PcSaveSync\config.ini` (token Google zaszyfrowany DPAPI: odczyta go tylko Twoje konto Windows),
- dziennik: `%LOCALAPPDATA%\PcSaveSync\log.txt` (*Ustawienia → Dziennik*),
- kopie bezpieczeństwa: `%LOCALAPPDATA%\PcSaveSync\safety\`.

## Kod

```
src/ui.c        okno główne, ustawienia, przywracanie, usuwanie, zasobnik, teksty EN/PL
src/engine.c    kolejka zadań, backup, przywracanie, wstrzymywanie w trakcie gry
src/locator.c   wyszukiwanie folderów z save'ami
src/watcher.c   wykrywanie uruchomionych/zamkniętych gier
src/drive.c     Google Drive (logowanie kodem, wysyłanie kawałkami, lista, pobieranie, usuwanie,
                duplikaty, miejsce na Drive) + nazwy gier ze sklepu Steam
src/http.c      HTTPS przez WinHTTP
src/archive.c   tar + bezpieczna podmiana folderu
src/config.c    ustawienia (DPAPI dla tokenu), autostart
src/util.c      tekst, pliki, log, JSON
src/app.rc      okna dialogowe, ikona, manifest
```

Licencja: MIT.
