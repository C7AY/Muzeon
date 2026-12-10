> **ЮРИДИЧЕСКОЕ УВЕДОМЛЕНИЕ И ОТКАЗ ОТ ОТВЕТСТВЕННОСТИ (DISCLAIMER)**
>
> Настоящее программное обеспечение (**Muzeon**) разработано исключительно в образовательных, исследовательских и демонстрационных целях для изучения принципов сетевого программирования на C++ (WinHTTP), парсинга структурированных данных (HTML/JSON), работы с мультимедийными контейнерами и метаданными (ID3v2, MP4, FLAC, Ogg Vorbis, WMA), транскодирования аудио через Windows Media Foundation, а также проектирования графических интерфейсов под ОС Windows (Win32 API / DirectX 11 / Dear ImGui).
>
> Проект **не предназначен** для нарушения авторских и смежных прав, обхода технических средств защиты авторских прав (DRM) или неправомерного копирования и распространения охраняемых законом аудиовизуальных произведений. Пользователь несет полную и единоличную юридическую ответственность за соблюдение применимого законодательства об интеллектуальной собственности и условий использования (Terms of Service) любых сторонних веб-ресурсов.

# Muzeon

![License: MIT](https://img.shields.io/badge/License-MIT-brightgreen.svg)
![Platform: Windows](https://img.shields.io/badge/Platform-Windows%2010%20%2F%2011-blue.svg)
![Standard: C++20](https://img.shields.io/badge/C%2B%2B-20-orange.svg)

Нативное настольное Windows-приложение на **C++20** для поиска, предварительного прослушивания, каталогизации, пакетной конвертации, синхронного чтения текстов и очистки метаданных аудиофайлов из открытых и сетевых источников.

## Основные возможности

* **Поиск музыки (`ParserEngine`):**
  * Поиск треков и альбомов (быстрый тумблер «Треки / Альбомы») с выбором режима («Полный трек» / «Превью (30 сек)») и фильтрацией по форматам (`MP3` по умолчанию, `M4A`, `FLAC`, `WAV`, `OGG`, `Все`).
  * Встроенная панель фильтрации и сортировки (`Сортировать`) по названию, исполнителю, длительности, формату и источнику — доступна в поиске музыки, альбомах, избранном, волне и парсере по ссылке.
* **Волна (чарты Top 200 из двух источников):**
  * **Shazam Top 200:** Мир, Россия, США.
  * **Apple Music Top 200:** Мир, Америка, Европа, Россия.
  * Автоматический подбор полных версий треков вместо 30-секундных тизеров и автоматический пропуск недоступных потоков при переключении в плеере.
* **Поиск по тексту песни и интерактивное окно караоке (`ParserEngine`, `AudioPlayer`):**
  * Поиск композиций по 1–2 строчкам из текста (LRCLib, Genius и открытые базы текстов).
  * Панель текста и перевода прямо в плеере: плавная анимация подсветки активной строки, плавная автопрокрутка (с паузой при ручной прокрутке колесом мыши), перемотка по клику на строку, перевод текста (`RU` / `EN`), кнопка разворачивания на всё окно (без перекрытия плеера) и сохранение текста в `.txt` по названию трека с учётом текущего состояния перевода (оригинал или оригинал + перевод).
* **Избранное (`favorites.json`):**
  * Добавление треков в избранное одним кликом, отслеживание уже скачанных файлов, фильтрация и пакетная загрузка в подпапку `Избранное` (или `Favorites` для английского интерфейса).
* **Многопоточный парсер по ссылке (`WebBrowserHost`, `ParserEngine`):**
  * Извлечение аудиопотоков и метаданных по ссылкам SoundCloud, zaycev.net, muzritm.top, Archive.org и других музыкальных страниц (поддержка HTML, JSON-LD, `data-song`, `data-musmeta`, Archive.org Metadata API).
  * Дозаполнение тегов `ID3v2` по HTTP Range-запросам без полной загрузки файла и опциональная интеграция с **Microsoft Edge WebView2**.
* **Нормалайзер и лечение метаданных (`Sanitizer`, `TagWriter`):**
  * Пакетное сканирование папки, удаление рекламных ссылок, доменов и спама из имён файлов и тегов (`ID3v2`, `MP4`, `FLAC`, `OGG Vorbis`, `WMA`, `WAV`), переименование файлов со странными именами по метаданным и сохранение чистых копий в отдельную подпапку (`Очищенные` / `Cleaned`).
* **Пакетный аудиоконвертер (`AudioConverter`):**
  * Преобразование локальных аудиофайлов в **MP3**, **M4A (AAC)**, **WAV (16-бит PCM)** или **WMA** с выбором битрейта (`128–320 kbps`), переносом тегов и обложек альбомов и сохранением результатов в отдельную подпапку внутри выбранной директории.
* **Аппаратно-ускоренный интерфейс, плеер и настройки (`Dear ImGui` + `DirectX 11`):**
  * Адаптивная вёрстка форм и таблиц, минимальный размер окна `940×640` для защиты от перекрытия элементов, сглаженные векторные иконки и мип-текстуры логотипа/обложек.
  * Раздел **«Настройки»**: выбор папки сохранения, тёмной/светлой/системной темы оформления и русского/английского языка (по умолчанию берутся из системы). Позиция, размеры окна, состояние развёртывания, громкость и режим «без звука» сохраняются между запусками.
  * Встроенный аудиоплеер (`miniaudio` + Windows Media Foundation) с обложкой, повторным воспроизведением, регулировкой громкости и поддержкой **мультимедийных клавиш клавиатуры (`Fn`)** — «Предыдущий трек», «Пауза / Воспроизведение», «Следующий трек» и «Стоп» как в активном окне, так и глобально в фоне.

## Скриншоты интерфейса

### 1. Поиск музыки
![Поиск музыки](pic/search.png)

### 2. Избранное и пакетная загрузка
![Избранное](pic/favorites.png)

### 3. Волна
![Волна](pic/wave.png)

### 4. Поиск трека по тексту песни
![Поиск по тексту](pic/lyrics_search.png)

### 5. Нормалайзер и лечение метаданных
![Нормалайзер](pic/normalizer.png)

### 6. Парсер аудио по ссылке
![Парсер по ссылке](pic/url_parser.png)

### 7. Конвертер аудиофайлов
![Конвертер](pic/converter.png)

## Хранение данных и конфигурации

Приложение автоматически создает рабочие файлы и директории при первом запуске:

* **Конфигурация приложения (`settings.json`) и список избранного (`favorites.json`):**  
  Сохраняются в локальной директории данных текущего пользователя Windows:
  ```text
  %LOCALAPPDATA%\Muzeon\settings.json
  %LOCALAPPDATA%\Muzeon\favorites.json
  ```
  *(В `settings.json` хранятся папка сохранения, тема оформления, язык интерфейса, положение и размеры окна, уровень громкости и состояние отключения звука).*

* **Директория загрузки аудиофайлов по умолчанию:**  
  Создается в папке «Загрузки» (`FOLDERID_Downloads`):
  ```text
  %USERPROFILE%\Downloads\Muzeon
  ```
  *(Папку сохранения можно изменить в разделе «Настройки» — кнопка шестерёнки в правом верхнем углу; избранное сохраняется в подпапку `Избранное` или `Favorites` внутри неё).*

## Архитектура проекта

* `src/main.cpp` — точка входа Win32-приложения, цикл DirectX 11 и Dear ImGui, навигация по вкладкам, панель настроек, плеер, окно текста песни с экспортом `.txt`, сохранение состояния и глобальные медиа-горячие клавиши.
* `src/ParserEngine.hpp / .cpp` — поиск треков и альбомов, парсинг чартов Волны (Shazam / Apple Music Top 200), поиск по тексту и перевод, извлечение прямых аудиопотоков (Archive.org, SoundCloud, zaycev.net, muzritm.top, nmuz.net, muzmo.cc и др.).
* `src/WebBrowserHost.hpp / .cpp` — парсер HTML-страниц, анализатор заголовков ID3v2 по HTTP Range и опциональный хост встроенного браузера Microsoft Edge WebView2.
* `src/AudioPlayer.hpp / .cpp` — движок потокового и локального воспроизведения (`miniaudio` + декодер Windows Media Foundation и `stb_vorbis`).
* `src/AudioConverter.hpp / .cpp` — пакетный конвертер аудиофайлов в MP3, M4A, WAV и WMA через Windows Media Foundation с переносом тегов и обложек.
* `src/Sanitizer.hpp / .cpp` — очистка имён файлов и метаданных от рекламных фрагментов, спама и недопустимых символов пути.
* `src/TagWriter.hpp / .cpp` — чтение, очистка и запись бинарных тегов и обложек через TagLib.
* `src/HttpClient.hpp / .cpp` — обёртка над WinHTTP с поддержкой редиректов, заголовков, Range-запросов и потокового скачивания.
* `src/Types.hpp` — общие структуры данных (`TrackMetadata`, `AlbumMetadata`, `TrackLyricsResult`, `LyricsCandidate`, `AudioFileTagInfo` и др.).
* `src/AppIconData.hpp`, `src/resource.h`, `src/resource.rc` — встроенная иконка приложения и Win32-ресурсы.

## Требования и сборка

* **ОС:** Windows 10 / Windows 11 (x64)
* **Компилятор:** MSVC с поддержкой стандарта **C++20** (Visual Studio 2022 / 2026)
* **Система сборки:** CMake 3.24+ (есть готовые пресеты `x64-debug` и `x64-release` с генератором Ninja в `CMakePresets.json`)
* **Зависимости:**
  * Системные библиотеки Windows SDK (`winhttp`, `d3d11`, `dxgi`, `dwmapi`, `shlwapi`, `ole32`, `shell32`, `advapi32`, `mf`, `mfplat`, `mfreadwrite`, `mfuuid`)
  * Пакеты из `vcpkg.json`: `imgui` (`win32-binding`, `dx11-binding`), `nlohmann-json`, `taglib`, `miniaudio`, `stb`, `miniz`
  * *Опционально:* `webview2` (фича `webview2` в `vcpkg.json`; при наличии активируется определение `MUZEON_HAS_WEBVIEW2=1`)

### Пример сборки через CMake

```bash
cmake --preset x64-release
cmake --build --preset x64-release
```

Либо вручную:

```bash
cmake -B build -S . -DCMAKE_TOOLCHAIN_FILE=[путь_к_vcpkg]/scripts/buildsystems/vcpkg.cmake
cmake --build build --config Release
```

## Лицензия

Этот проект распространяется под лицензией **MIT License**. Подробности приведены в файле [LICENSE](LICENSE).

```text
MIT License

Copyright (c) 2026 Muzeon Contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

---

> **ЗАКЛЮЧИТЕЛЬНОЕ ПРАВОВОЕ ПОЛОЖЕНИЕ**
>
> Данный программный код распространяется по принципу «КАК ЕСТЬ» («AS IS»), без каких-либо прямых или подразумеваемых гарантий. Авторы и разработчики проекта **Muzeon** категорически не поощряют пиратство и несанкционированное скачивание защищенного авторским правом контента. Используйте приложение исключительно для работы с материалами, находящимися в общественном достоянии (Public Domain), распространяемыми по свободным лицензиям (Creative Commons), либо с контентом, на загрузку которого у вас имеется прямое разрешение правообладателя.
