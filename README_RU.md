# ModernFpsBoost

[![Latest Release](https://img.shields.io/github/v/release/xKumorio/ModernFpsBoost?style=flat-square)](https://github.com/xKumorio/ModernFpsBoost/releases/latest)
[![Downloads](https://img.shields.io/github/downloads/xKumorio/ModernFpsBoost/total?style=flat-square)](https://github.com/xKumorio/ModernFpsBoost/releases)
[![Build](https://img.shields.io/github/actions/workflow/status/xKumorio/ModernFpsBoost/build.yml?branch=main&style=flat-square)](https://github.com/xKumorio/ModernFpsBoost/actions)

[English](README.md) | **Русский**

Глубокая оптимизация FPS для **GTA:SA 1.0 US**, **SA-MP 0.3.7 R1 / R2 / R3-1 / R4 / R5-1**, **0.3.DL-R1** и **open.mp**.
Каждый фикс вынесен в отдельную секцию `ModernFpsBoost.ini` (`enabled=1/0`) и управляется прямо в игре через меню **F10**.

Разработчик: [Softik Inquisitor](https://vk.ru/miurawr)

## Скачать

* **Прямая ссылка (последняя сборка CI):** [ModernFpsBoost.asi](https://github.com/xKumorio/ModernFpsBoost/releases/latest/download/ModernFpsBoost.asi)
* **Страница релизов:** [Releases](https://github.com/xKumorio/ModernFpsBoost/releases)
* **Сборки из исходников:** [GitHub Actions](https://github.com/xKumorio/ModernFpsBoost/actions)

### Установка
1. Поместите `ModernFpsBoost.asi` в корневую папку GTA:SA (рядом с `gta_sa.exe`).
2. `ModernFpsBoost.ini` со всеми описаниями создастся автоматически при первом запуске.
3. В игре нажмите **F10**, чтобы открыть меню настроек, живую статистику фиксов и встроенные профайлеры.

## Скриншоты меню (F10)

![Оптимизации](docs/screen_fixes.jpg)
![Lua профайлер](docs/screen_lua_profiler.jpg)
![Профайлер GTA и SA-MP](docs/screen_profiler.jpg)

## Основные оптимизации

* **GTA:SA (SSE2 / SSE3 / SSE4.1 и движок):**
  * Коллизии лучей, сфер, треугольников, боксов и отрезков на SSE2 (`ColTriSSE`, `ColBoxSSE`, `ColLinesSSE`, `ColPlaneCache`)
  * Матрицы RenderWare и `CMatrix`, фрустум камеры, скиннинг и скелетная анимация на SSE2 (`MatrixSSE`, `CMatrixSSE`, `FrustumSSE`, `AnimMathSSE`, `AnimBlendSSE`, `FrameSyncFast`, `SkinMatrixSSE`)
  * Математика частиц `Fx_c`, `atan2`, `floor/ceil` (SSE4.1), `(int)float` (SSE3), `stricmp` (`FxParticlesSSE`, `FastAtan2SSE`, `FloorSSE4`, `FtolSSE3`, `FastStricmpSSE`)
  * Отключение программного CPU-occlusion 2004 года (`OcclusionOff`), расширенный пул ОЗУ стриминга до 3.5 ГБ с авто-проверкой LAA (`StreamMemBoost`), O(1) поиск моделей и TXD с поддержкой FLA (`ModelNameLookup`, `TxdNameLookup`), отключение отладочных QPC-таймеров Rockstar (`DebugTimerOff`)
  * Умный опрос очереди сообщений Windows с мгновенным пробуждением по `GetInputState` (`MessagePumpFix`), троттлинг `SetCursorPos` (`CursorCenterFix`), батчинг радара (`RadarBatch`), кеш отражений машин (`EnvMapCache`), LOD машин и дальность прорисовки (`VehicleLod`, `DrawDistance`, `PedDrawDistance`)
* **SA-MP (все 6 версий: 0.3.7 R1–R5 и 0.3.DL-R1):**
  * Кеширование текста `ID3DXFont::DrawText` и шрифтов материалов (`TextCache`, `MaterialFontCache`)
  * Батчинг полосок HP/брони в один вызов `DrawPrimitiveUP` (`HealthBarBatch`), лёгкий StateBlock вместо `D3DSBT_ALL` (`SampStateBlockFix`), ленивый `Begin/End` тегов (`PlayerTagState`)
  * Быстрый `CObjectPool::DrawLast` без обнуления 8 КБ и пузырьковой сортировки (`ObjectDrawLastFast`), SSE2-проверка 3D-текста на объектах (`ObjectMatTextFast`), отсечение объектов и ганг-зон вне экрана (`SampObjectCull`, `GangZoneCull`)
  * Кеш проверки видимости ников (`NametagLOSCache`), кеш поиска объектов и аксессуаров (`ObjectFindCache`, `AccessoryFindCache`), кеш `VirtualProtect` (`UnprotectCache`), кеш опроса F1/F5/F10 (`SampKeyPollCache`), снятие фризов `Sleep(1)` при загрузке моделей (`SampModelWait`)
* **Arizona RP (автоматически активируются и отображаются во вкладке «Arizona» только на лаунчере Arizona):**
  * Ускорение MinGW SJLJ TLS без спинлоков (`ArizonaSjljTlsFast`), кеш `GetModuleHandleA` (`ArizonaModuleHandleCache`), кеш `GetFileAttributesA` (`ArizonaFileAttrCache`), кеш видимости 3D-текстов и ников в `_chat.asi` (`ArizonaChatLosCache`), O(1)-кеш `libPED::findPed` в `libcef.asi` (`ArizonaCefPedCache`) — всё универсально по сигнатурам/экспортам без привязки к оффсетам.
* **Совместимость со сторонними модами:**
  * Ускорение прослойки `SAMPFUNCS` (`SampfuncsDrawFast`), убран мёртвый цикл `CObject::Render` в `SilentPatchSA` (`SilentPatchObjectFix`), кеш `VirtualProtect` для `MoonLoader` и ASI-плагинов (`LuaMemProtectCache`, `AsiMemProtectCache`), фикс `Sleep(1)` в BASS (`AudioSleepFix`), отключение лога `RealSkybox` (`SkyboxLogOff`).

## Встроенные профайлеры

* **Lua-профайлер (`LuaProfiler`)** — нагрузка по каждому скрипту MoonLoader + построчное сэмплирование LuaJIT (1 мс) с просмотром исходного кода.
* **Профайлер GTA и SA-MP (`SampProfiler`)** — дерево вызовов `gta_sa.exe` и `samp.dll` (inclusive/self % и вызовов/с) и профилирование опкодов.
* **Профайлер фризов и инпут-лага (`SpikeProfiler`)** — разбор скачков времени кадра на CPU / Wait / Present, объём стриминга, page faults, стек главного потока и задержка ввода.

## Сборка из исходников

Требуется Visual Studio 2022 (компонент C++ x86):

```bat
build.bat
```

Готовый файл появится в `build\ModernFpsBoost.asi`.

## Ссылки

* **Нативный D3D11-рендер и графика Trilogy:** [ModernDisplay](https://github.com/xKumorio/ModernDisplay) — D3D9->D3D11 DXGI Flip Model, NVIDIA Reflex, Hi-Z куллинг и 3D-графика (отлично работает в связке с ModernFpsBoost)
* **Discord (баги и предложения):** https://discord.gg/zXYwGDajBh
* **Telegram:** https://t.me/softik_inquisitor
* **YouTube:** https://www.youtube.com/@softikq

---

© 2026 [Softik Inquisitor](https://vk.ru/miurawr). Все права защищены.
