> **ЮРИДИЧЕСКОЕ УВЕДОМЛЕНИЕ И ОТКАЗ ОТ ОТВЕТСТВЕННОСТИ (DISCLAIMER)**
>
> Настоящее программное обеспечение (**Muzeon**) разработано исключительно в образовательных, исследовательских и демонстрационных целях для изучения принципов сетевого программирования на C++ (WinHTTP), парсинга структурированных данных (HTML/JSON), работы с мультимедийными контейнерами и метаданными (ID3v2, FLAC, Ogg Vorbis), а также проектирования графических интерфейсов под ОС Windows (Win32 API / Direct2D).
>
> Проект **не предназначен** для нарушения авторских и смежных прав, обхода технических средств защиты авторских прав (DRM) или неправомерного копирования и распространения охраняемых законом аудиовизуальных произведений. Пользователь несет полную и единоличную юридическую ответственность за соблюдение применимого законодательства об интеллектуальной собственности и условий использования (Terms of Service) любых сторонних веб-ресурсов.

# Muzeon

![License: MIT](https://img.shields.io/badge/License-MIT-brightgreen.svg)
![Platform: Windows](https://img.shields.io/badge/Platform-Windows%2010%20%2F%2011-blue.svg)
![Standard: C++20](https://img.shields.io/badge/C%2B%2B-20-orange.svg)

Нативное настольное Windows-приложение на **C++20** для поиска, предварительного прослушивания, каталогизации, конвертации и очистки метаданных аудиофайлов из открытых и легальных источников (таких как Internet Archive / Archive.org, Jamendo и др.).

## Основные возможности

* **Поиск музыки и поиск по тексту (`ParserEngine`):**
  * Поиск композиций и альбомов с фильтрацией по форматам и длительности (полный трек / превью).
  * Поиск треков по фрагменту текста песни (через открытые базы текстов, включая LRCLib и Genius).
* **Многопоточный парсер по ссылке (`WebBrowserHost`, `ParserEngine`):**
  * Извлечение аудиопотоков и метаданных по прямым ссылкам на страницы, треки и плейлисты (поддержка JSON-LD, `data-song`, `data-musmeta`, Archive.org Metadata API и др.).
  * Интеллектуальное дозаполнение тегов: параллельное чтение заголовков `ID3v2` (UTF-8, UTF-16 LE/BE, Windows-1251, ISO-8859-1) по HTTP Range-запросам без необходимости полной загрузки файла.
  * Опциональная интеграция с **Microsoft Edge WebView2** для анализа динамических страниц.
* **Нормалайзер и очистка метаданных (`Sanitizer`, `TagWriter`):**
  * Пакетное сканирование локальных папок, автоматическое удаление рекламных вставок, доменов, спам-тегов и недопустимых символов из имен файлов и тегов (`ID3v2.3`, `FLAC`, `OGG Vorbis`) с сохранением чистых копий в отдельную подпапку.
  * Прямая запись метаданных и встраивание обложек альбомов (`APIC` / `METADATA_BLOCK_PICTURE`).
* **Пакетный аудиоконвертер:**
  * Перекодирование локальных аудиофайлов в выбранный формат и битрейт с переносом тегов и обложек.
* **Аппаратно-ускоренный интерфейс и плеер (`MainWindow`, `AudioPlayer`):**
  * Кастомный рендеринг интерфейса на **Direct2D** и **DirectWrite** без тяжелых сторонних UI-фреймворков.
  * Встроенный аудиоплеер для потокового и локального воспроизведения с поддержкой избранного, очереди, перемотки и регулировки громкости.

## Скриншоты интерфейса

> *Примечание: замените имена файлов в папке `Pic/` ниже на актуальные имена загруженных скриншотов.*

### 1. Поиск музыки
![Поиск музыки](pic/search.png)

### 2. Избранное и пакетная загрузка
![Избранное](pic/favorites.png)

### 3. Поиск трека по тексту песни
![Поиск по тексту](pic/lyrics_search.png)

### 4. Нормалайзер и лечение метаданных
![Нормалайзер](pic/normalizer.png)

### 5. Парсер аудио по ссылке
![Парсер по ссылке](pic/url_parser.png)

### 6. Конвертер аудиофайлов
![Конвертер](pic/converter.png)

## Хранение данных и конфигурации

Приложение автоматически создает рабочие директории при первом запуске:

* **Конфигурация приложения (`settings.json`):**  
  Сохраняется в директории данных текущего пользователя Windows:
  ```text
  %APPDATA%\Muzeon\settings.json
  ```
  *(В файле хранятся выбранная директория загрузки, параметры сортировки, структура подпапок и пользовательские правила очистки тегов. Если переменная `APPDATA` недоступна, используется папка `Muzeon_Data\settings.json` рядом с исполняемым файлом).*

* **Директория загрузки аудиофайлов по умолчанию:**  
  Создается в системной библиотеке «Музыка» (`FOLDERID_Music`):
  ```text
  %USERPROFILE%\Music\Muzeon_Downloads
  ```
  *(Путь можно изменить в разделе «Настройки» внутри приложения).*

## Архитектура проекта

* `main.cpp` — точка входа Win32-приложения, инициализация COM, GDI+ и главного цикла сообщений.
* `MainWindow.hpp / .cpp` — главное окно, кастомный рендеринг на Direct2D/DirectWrite, обработка пользовательского ввода и маршрутизация вкладок.
* `AppState.hpp / .cpp` — управление состоянием приложения, избранным, очередью загрузок и сериализацией настроек в JSON.
* `HttpClient.hpp / .cpp` — обертка над WinHTTP с поддержкой потокового скачивания, Range-запросов, таймаутов и кодирования URL.
* `ParserEngine.hpp / .cpp` — логика поиска музыки, поиска по тексту и извлечения метаданных из поддерживаемых источников.
* `WebBrowserHost.hpp / .cpp` — парсер HTML-страниц, анализатор заголовков ID3v2 и хост встроенного браузера WebView2.
* `Sanitizer.hpp / .cpp` — модуль нормализации строк, удаления рекламного мусора и формирования безопасных имен файлов.
* `TagWriter.hpp / .cpp` — низкоуровневая запись бинарных тегов и обложек в аудиоконтейнеры MP3, FLAC и OGG.
* `AudioPlayer.hpp / .cpp` — движок воспроизведения аудиопотоков.
* `Types.hpp` — общие структуры данных (`TrackMetadata`, `DownloadTask`, `AppSettings`).

## Требования и сборка

* **ОС:** Windows 10 / Windows 11 (x64)
* **Компилятор:** MSVC с поддержкой стандарта **C++20** (Visual Studio 2022)
* **Система сборки:** CMake 3.20+
* **Зависимости:**
  * Стандартные библиотеки Windows SDK (`winhttp.lib`, `d2d1.lib`, `dwrite.lib`, `windowscodecs.lib`, `shell32.lib`, `ole32.lib`, `gdiplus.lib`)
  * `nlohmann-json` (подключается через vcpkg или CMake `FetchContent`)
  * *Опционально:* `Microsoft.Web.WebView2` (при наличии активируется флаг `MUZEON_HAS_WEBVIEW2`)

### Пример сборки через CMake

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
