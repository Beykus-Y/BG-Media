# BG Media — архитектура

## 1. Цель и границы

BG Media — самостоятельный кроссплатформенный мультимедийный движок. Первый этап
реализует музыкальный анализ и синхронизацию хореографии; его можно использовать
без BeyGram, без сети и без конкретного UI.

Текущий результат этапа:

- `bgmedia_core` — независимая C++20-библиотека: анализ PCM, карта ударов,
  басовые акценты, тишина, кеш, модель времени, расчёт хореографии.
- `bgmedia_vrm` — импорт VRM 0.x (GLB/glTF 2.0, cgltf, stb_image), bind pose и
  humanoid mapping; без SDL.
- `bgmedia_rig` — generic humanoid retargeter `CharacterPose → local transforms`
  с two-bone foot IK; без SDL.
- `bgmedia_sdlgpu` — независимый SDL_GPU offscreen-рендерер (sRGB color, D32
  depth, skinning, alpha, mip-текстуры); отдаёт RGBA8-кадр в Desktop.
- `bgmedia_miniaudio` — адаптер декодирования WAV/MP3/FLAC.
- `apps/desktop` — SDL3-приложение: окно, UI SDL_Renderer, miniaudio playback,
  композитинг 3D-кадра, но сам движок об этих зависимостях не знает.
- `tools` — headless-анализ, 3D preview, генератор синтетических треков,
  benchmark.

Видеоплеер, сервер и Telegram-интеграция в этот этап намеренно не входят.
VRM 0.x и 3D-персонаж реализованы; подробности и ограничения:
[docs/VRM_INTEGRATION.md](VRM_INTEGRATION.md).

## 2. Направление зависимостей

```text
apps/desktop (SDL3 window + SDL_Renderer UI + miniaudio playback)
   │
   ├── bgmedia_miniaudio (только decoder adapter)
   ├── bgmedia_sdlgpu (SDL_GPU offscreen renderer)
   │      ├── bgmedia_vrm (cgltf/stb_image, no SDL)
   │      └── bgmedia_rig (no SDL)
   └── bgmedia_core
         ├── audio      : PcmBuffer, WAV decoder, decoder interfaces
         ├── analysis   : STFT, onset, tempo, beats, bass, silence, sections
         ├── cache      : versioned binary analysis cache
         ├── sync       : TransportSnapshot + PlaybackClock
         ├── choreography: DanceCue + CharacterPose, media-time sampling
         └── render     : ICharacterPresenter (no SDL types)

bgmedia_rig
   ├── motion3   : BG Motion 3.1 DanceClip / MusicalTimeline / DancePlayer
   └── animation : HumanoidRetargeter (CharacterPose и ClipPose, foot IK)
```

Правила:

1. `bgmedia_core` не включает SDL, miniaudio, JNI, Android, iOS и не открывает
   аудиоустройство.
2. KissFFT скомпилирован внутри core как object library; наружу FFT-зависимость
   не протекает.
3. Декодирование и воспроизведение — разные роли. `IAudioDecoder` отдаёт PCM;
   `IPlaybackController` принимает команды play/pause/seek/rate и отдаёт
   `TransportSnapshot`. Плеер может быть miniaudio, AAudio, AVFoundation или
   тестовый fake.
4. Анализ не зависит от FPS. Хореография сэмплируется по media time.
5. `apps/desktop` — единственное место, где есть окно, мышь, файловый диалог и
   звуковая карта.

## 3. Модульные имена на будущее

Концептуальные модули не создают лишних библиотек сейчас, но архитектура уже
разделена по их ответственности:

| Модуль | Назначение | Текущее состояние |
|---|---|---|
| **BG Audio** | декодирование, аудиовыход, микширование | decode adapter; воспроизведение в host-приложении |
| **BG Video** | очередь локальных MP4, декодер и синхронизация вывода | опциональный FFmpeg/SDL3 demo, [сборка и контракт](video/feed.md) |
| **BG Beat** | BPM, удары, onset, бас, тишина | `bgmedia_core/analysis` |
| **BG Motion 2.0** | хореография, cues, CharacterPose | `bgmedia_core/choreography` |
| **BG Motion 3.0** | авторские клипы, BeatClock, расписание, Auto | `bgmedia_rig/motion3` |
| **BG Motion 3.1** | MusicalTimeline, accent map, downbeat alignment, safe time warp | `bgmedia_rig/motion3` |
| **BG Sync** | общая модель времени, latency, seek, rate | `bgmedia_core/sync` |
| **BG VRM** | GLB/VRM 0.x, humanoid rig, textures | `bgmedia_vrm` |
| **BG Rig** | retargeting BG Motion в humanoid-кости, IK | `bgmedia_rig` |
| **BG Render 3D** | SDL_GPU offscreen scene, skinning, MToon-lite | `bgmedia_sdlgpu` |
| **BG Effects** | эффекты поверх медиа | интерфейсы появятся вместе с видеослоем |

Новые модули должны подключаться как отдельные CMake-таргеты/адаптеры, не меняя
публичные типы анализа. Например, BG Video сможет использовать тот же
`TransportSnapshot` и `PlaybackClock`, не затрагивая `Analyzer`. VRM-модуль
подключён именно так: `bgmedia_core` не включает ни SDL, ни cgltf, ни GPU-типы;
`bgmedia_rig` знает только `CharacterPose` и `VrmModel`.

### 3.1 3D-конвейер

```text
media PCM → Analyzer → BeatClock ─────────────────────┐
                           │                          │
                     BG Motion 3.1 schedule           │
                           ▼                          │
                     ClipPose (musical beats)         │
                           │                          │
media PCM → Analyzer → CharacterPose (2.0 fallback) ──┤
                           ▼                          │
    → HumanoidRetargeter (generic, no model indices) ─┘
    → node globals + root transform + foot IK
    → skin palette = model * jointGlobal * inverseBind
    → SDL_GPU offscreen (color + D32) → readback
    → SDL_Texture in existing SDL_Renderer UI
```

SDL_Renderer и SDL_GPU не делят окно/контекст. SDL_GPU владеет только
отдельным offscreen-устройством; UI получает уже готовые пиксели. Это
осознанная граница, а не недокументированное совместное владение контекстом.

## 4. Модель времени

Единая аннотация: **`BGMEDIA_TIME_SECONDS`** — секунды в таймлайне исходного
медиа. Это не wall clock, не кадры и не семплы.

`TransportSnapshot` содержит:

- `sourcePosition` — позиция следующего исходного семпла/кадра, который плеер
  будет рендерить;
- `duration`;
- `playing`;
- `rate`;
- `outputLatency` — уже отрендеренный объём, который ещё не дошёл до колонок;
- `discontinuity` — счётчик seek/stop/loop-событий;
- `hostTime` — монотонное время хоста.

`PlaybackClock`:

1. вычитает latency с учётом rate;
2. экстраполирует позицию между нерегулярными callback-снапшотами;
3. плавно исправляет мелкий jitter и не даёт курсору идти назад во время
   воспроизведения;
4. делает snap при seek, смене rate, смене play/pause и большом расхождении.

Это модель, пригодная и для будущего видео: видео-кадр выбирается по
presentation timestamp относительно той же audible media time, а не по FPS.

## 5. Анализ

### 5.1 Вход

`AudioData` (interleaved float) → `PcmBuffer` (mono + fingerprint). Анализ
принимает только `PcmBuffer`, поэтому не знает ни путь, ни формат, ни плеер.
Источник может быть WAV, MP3, FLAC, а на Android — MediaCodec.

### 5.2 STFT и спектральные признаки

- Hann window; по умолчанию 2048 samples / hop 512 при 44.1–48 кГц
  (auto: 512/1024/2048 для низких/средних/высоких sample rate).
- 80 mel-подобных лог-полос; 48 полос для компактного spectrogram.
- Spectral flux по лог-энергиям, low-band flux (< 180 Гц), RMS.
- Onset envelope: вычитание локальной медианы, мягкое сглаживание,
  нормализация по 98-му перцентилю. Отдельно хранится sharp-envelope для
  точного времени пиков.
- Для tempo используется pulse envelope с акцентом на низкие частоты:
  `max(lowEnv, 0.35 * fullEnv)`. Это не даёт хай-хэтам «удвоить» BPM, но
  оставляет рабочим материал без баса.

### 5.3 Темп и метрический уровень

1. Autocorrelation broadband onset/pulse envelope.
2. Кандидаты BPM из локальных максимумов плюс семейство уровней:
   `1/3, 1/2, 2/3, 3/4, 1, 4/3, 3/2, 2, 3`. Это важно для 12/8, half-time
   и offbeat-материала; прежняя модель генерировала только 2:1.
3. Для кандидата ищется фаза и считается:
   - precision попаданий предсказанных ударов в onsets с поправкой на
     случайное совпадение (density normalization),
   - on/off контраст,
   - low-band pulse evidence: hit rate и контраст по отфильтрованному
     `lowEnergyRatio` низкочастотному envelopes,
   - autocorrelation поддержка.
   Старые coverage/onset-hit-rate не входят в выбор уровня: они монотонно
   растут с плотностью сетки и были основной причиной выбора tatum вместо
   пульса.
4. Кандидат-субгармоника получает поддержку, только если у более медленного
   родительского уровня есть не меньшая low-band pulse evidence. Это не
   жёсткая фиксация BPM: уровни оцениваются по музыкальной энергии.
5. `bpmConfidence` — эвристическая оценка периодичности/BPM, не вероятность.
   Для уровня есть отдельный `bpmLevelConfidence`; альтернативы остаются в
   `bpmCandidates`. `octaveAmbiguous` теперь означает любую метрическую
   неоднозначность (2:1, 3:1, 3:2, 4:3), а UI пишет `METRIC AMBIGUOUS`, не
   `STABLE`.

Для темпа с изменением:

- локальные окна 6 с с шагом 1.5 с;
- стабильные сегменты выделяются только при согласии нескольких окон;
- между ними создаётся `TempoTransition` с пониженной уверенностью;
- `tempoStable=false`, и UI не показывает переход как «достоверный BPM».

`result.bpm` при смене темпа — удобное агрегированное число для сортировки/логов.
Оно **не** является утверждением, что весь трек имеет этот темп; источник
истины — `tempoSegments` + `tempoTransitions`.

### 5.4 Beat tracking

- Ellis-style dynamic programming по **beat evidence**:
  broadband onset envelope + отфильтрованный low-frequency pulse;
- локальный период берётся из tempo-структуры (может меняться);
- анализ идёт по непрерывным не-тихим областям, поэтому в длинной тишине удары
  не выдумываются;
- удары, найденные DP, привязываются к ближайшему onset-пику в пределах ~55 мс;
- phase rescue применяется только когда текущая сетка почти не имеет low-band
  поддержки (`basePulse < 0.15`), иначе сильный syncopated bass мог бы увести
  beat на offbeat;
- слабые доли, продолженные сеткой без прямого onset, помечаются
  `extrapolated=true` и имеют низкую confidence;
- meter/downbeat: grid index накапливается по фактическому времени и локальному
  периоду, а не по индексу вектора; один пропущенный удар больше не сдвигает
  все следующие такты. Фаза оценивается по low-band pulse/energy, first-beat
  используется как слабый tie-break; `meterConfidence`/`downbeatConfidence`
  честно низкие при равномерном пульсе;
- timestamps onset/beat используют середину нового аудиоинтервала STFT-кадра,
  а не центр окна: это устраняет систематическое опережение примерно на
  13–14 мс;
- на каждом ударе есть `beatInBar`, `barIndex`, `downbeat`, `strength`,
  `confidence`.

### 5.5 Басовые акценты

Басовый акцент — не «громкий всплеск». Кандидат принимается, если:

- пик low-envelope;
- доля **линейной энергии** ниже ~180 Гц достаточно велика;
- есть ненулевой low-band spectral flux;
- пик не находится в тишине.

Broadband swell (шум/тарелки) даёт высокую общую громкость, но малую долю
низкочастотной энергии и отбрасывается. Причины решения сохраняются в
`lowBandRatio`, `strength`, `confidence`, `nearestBeat`, `offsetFromBeat`.
Несколько басовых нот между ударами могут попасть в карту — это реальные
низкочастотные события, а не ложные срабатывания по громкости.
`nearestBeat` выставляется только при попадании в local-period окно
(не более 28% IBI); offbeat-бас остаётся событием с `nearestBeat=-1` и не
превращается в BassDip в choreography.

### 5.6 Тишина и секции

- RMS threshold относительно 95-го перцентиля (по умолчанию −42 dB);
- регионы короче 0.8 с не репортятся;
- удары и басовые акценты в тишине не создаются;
- `activeRatio` используется в confidence;
- секции — консервативная energy novelty эвристика; уверенность низкая и не
  выдаётся за структурный анализ.

## 6. Кеш

- Ключ: `contentHash(PCM) + config.fingerprint()`, в который входит
  `kAnalyzerVersion`.
- Формат: magic `BGMedia1`, версии формата/схемы/анализатора, размеры,
  payload + checksum. `kAnalyzerVersion=2`, schema/cache format `2` после
  изменения метрической семантики BG Beat; старые записи должны стать miss.
- Payload хранит раздельные `bpmConfidence`, `bpmLevelConfidence`,
  `beatPhaseConfidence`, `downbeatConfidence`.
- Запись атомарная: temp-файл → rename.
- Загрузка проверяет магию, версии, ключи, checksum, диапазоны времени,
  размеры массивов. Битый файл — `Corrupt`, а не падение и не частичный
  результат.
- Кеш не содержит путей, поэтому перемещение/переименование файла не мешает
  попаданию (при совпадении PCM).
- Кеш не является публичным форматом обмена; для Android/JNI лучше
  сериализовать события в JSON/flatbuffer, а не читать `.bgm` напрямую.

## 7. BG Motion 2.0 и рендеринг

`ChoreographyBuilder` — чистая функция от `AnalysisResult`. В версии 2.0 он
строит не только legacy-cues, но и непрерывный `MotionKeyframe` timeline
([docs/MOTION.md](MOTION.md)):

- ключи на под-битовой сетке, точных ударах, границах бара, anticipation и
  release-окнах;
- кроссфейд базовых движений до границы бара;
- `AccentTarget` для каждого beat с позой, которая достигается в точный
  музыкальный момент;
- freeze в тишине и плавный fade к нему;
- шесть движений: Bounce, Sway, ArmWave, HeadNod, BassDip, AccentPose;
- `ChoreographySampler::sample(choreography, mediaSeconds)` интерполирует
  соседние keyframes (кубический Hermite или выбранный easing) и возвращает
  расширенный `CharacterPose`;
- `sampleStepped()` сохранён для сравнения со старым ступенчатым поведением;
- `sampleWithDebug()` отдаёт индексы keyframes, blend, easing и phase для
  debug-панели.

`CharacterPose` остаётся backend-independent: старые поля сохранены, добавлены
суставы головы/коленей/локтей, chest twist, hip shift и rotation с
shortest-arc интерполяцией. `ICharacterPresenter` — интерфейс для SDL-демо,
спрайтов, Live2D, glTF, Telegram-аватара и т.д. Engine не содержит типов
графического API.

SDL-демо рисует робота из примитивов, но это лишь один presenter. Ноги решаются
двухзвенной IK с закреплёнными стопами, поэтому bob/dip не вызывают скольжения.
Замена рендерера не требует изменений в анализе или хореографии.

### Гарантия акцента в удар

1. Builder вычисляет `AccentTarget.pose` в точное время beat.
2. В этот же момент добавляется `MotionKeyframe` с тем же результатом.
3. Sampler при совпадении media time с ключом (1e-6 с) возвращает позу ключа
   напрямую, без размытия интерполяцией.
4. Accent overlay имеет weight 1 ровно в beat time (подготовка 0→1, затем
   короткий hold и release 1→0).
5. `tests/test_motion.cpp` проверяет каждый `AccentTarget` с порогом 2e-4.

Anticipation начинается до удара, целевая поза достигается на ударе,
follow-through/инерция продолжаются после него.

## 7.2 BG Motion 3.0

BG Motion 3.0 — отдельный слой, а не замена 2.0. Публичные типы лежат в
`include/bgmedia/motion3/`, реализация — в `src/motion3/`, и она собрана в
`bgmedia_rig`, потому что клипы адресуются humanoid-костями:

```text
BG Beat analysis ─► BeatClock ─► DanceDirector ─► DanceSchedule
                                                  │
                                    DancePlayer ◄─┘
                                        │
                                        ▼
                                    ClipPose
                                        │
                             HumanoidRetargeter.applyClip
                                        │
                             root transform + foot IK
```

Ключевые границы:

- `HumanoidClip` — данные, не код: JSON `bgmotion.clip`, кватернионы и
  height-relative позиции. Нет индексов узлов конкретной VRM.
- `BeatClock` — единственная связь времени и музыки; клип не имеет своего
  таймера.
- `DanceSchedule` — чистая функция media time; crossfade является частью
  расписания, поэтому seek/pause не ломают переход.
- `DancePlayer` — фасад для host: library + mode + grid + update(time).
- `HumanoidRetargeter::applyClip` — отдельный путь ретаргетинга: ноги решаются
  IK из stage-space целей, а root вынесен в `modelTransform/rootOffset` и
  применяется рендерером.
- `bgmedia_core` не знает про VRM, SDL и GPU; BG Beat и BG Sync не изменены.

Планировщик Auto строит расписание целиком из `AnalysisResult`; он не
мутирует анализ и не запускает второй плеер. Manual и Auto используют один и
тот же `DanceSchedule`, поэтому переходы, seek и one-shot ведут себя
одинаково.

Подробный формат, хореография, QA и ограничения:
[docs/BG_MOTION_3.md](BG_MOTION_3.md).

### 7.3 BG Motion 3.1 — музыкальная синхронизация

BG Motion 3.1 добавляет между BG Beat и планировщиком отдельный музыкальный
слой, не меняя границу `bgmedia_core`:

```text
BG Beat (AnalysisResult)
   │  beat times, meter, onsets, bass, silence
   ▼
MusicalTimeline        BeatClock + meter/downbeat confidence + AccentEvent[]
   │                   subdivision, compound feel, silence weight
   ▼
DanceDirector          downbeat/entry alignment, phrase planning
   │
   ▼
DanceSchedule          pure media-time segment sampling
   │  MusicalTimeWarp (optional, C1, bounded)
   ▼
ClipPose → HumanoidRetargeter → foot IK → renderer
```

- `MusicalTimeline` не зависит от VRM/SDL и не меняет `AnalysisResult`.
- `MusicalTimeWarp` не двигает root, hips и цели стоп; по умолчанию модулирует
  только верхнюю часть тела. Контакты и IK остаются в том же retargeter-пути.
- `DanceDirector` использует downbeat только при
  `MusicalTimeline::downbeatTrusted()`; при низкой уверенности откатывается на
  beat-level.
- Смена BPM/сетки вызывает `rebase()`, seek — `reseed()`; оба сохраняют
  музыкальную фазу и не создают скачка позы.
- `DancePlayer` остаётся фасадом; host передаёт audible media time.
- Desktop показывает beat/bar, downbeat confidence, accent/bass, warp
  phase/rate и alignment error; профиль `off/soft/expressive` сохраняется в
  `<cache>/motion-profile.cfg`.

Подробности, формулы, baseline/3.1 и ограничения:
[docs/BG_MOTION_3_1.md](BG_MOTION_3_1.md).

## 8. Точки расширения под BG Video / BG Effects

Сейчас видео не реализовано. Чтобы добавить его без переписывания ядра:

1. **Общий clock.** `TransportSnapshot` + `PlaybackClock` уже отделяют
   audible media time от источника и FPS. Видео будет использовать тот же
   clock (audio-master) и выбирать кадр по PTS.
2. **Видео-декодер как адаптер.** Добавить `video/IVideoDecoder`, который
   отдаёт кадры с `presentationTimeSeconds`, по аналогии с
   `audio/IAudioDecoder`. Ядро анализа не меняется.
3. **Video track / compositor.** `BG Video` сможет владеть списком
   видео-треков, каждый со своим offset/clock mapping. Общая модель времени
   останется одна; при необходимости добавится `MediaTimeline` с
   track offsets, но `TransportSnapshot` уже содержит нужные поля.
4. **Effects.** BG Effects подключается как цепочка presenter/compositor
   поверх готового кадра; он не должен влиять на анализ.
5. **Синхронизация.** Аудио — master clock. Видео выбирает ближайший кадр не
   позже audible времени; при отставании — drop, при опережении — hold.
   `PlaybackClock` уже умеет latency/rate/seek.
6. **Сборка.** `bgmedia_video` будет отдельным CMake-таргетом, который
   линкуется только теми приложениями, которым нужен видео. Core и тесты
   останутся без SDL/FFmpeg/MediaCodec.
7. **Кеш.** Анализ и видео-индексы будут разными артефактами с независимыми
   версиями. Это позволит обновлять анализ без инвалидации видео-кеша.

## 9. Потоки и производительность

- `Analyzer` — immutable и thread-safe для параллельных вызовов.
- UI запускает декодирование + анализ в отдельном `std::thread`; прогресс
  передаётся через атомарные значения и mutex-protected stage.
- GUI не блокируется во время анализа; можно отменить загрузку/начать новую.
- Кэш проверяется до анализа.
- Анализ не привязан к FPS; экран может рендериться 30/60/144 Гц, а
  хореография останется в media time.
- Измерения: `docs/MEASUREMENTS.md`.

## 10. Ошибки и честность результатов

- Ошибки декодирования/анализа возвращаются как `AnalysisReport`/`DecodeResult`,
  а не молчаливые пустые данные.
- Кеш: `Hit / Miss / Corrupt / Error`.
- BPM: confidence + альтернативы + octave flag.
- Смена темпа: stable segment vs uncertain transition.
- Beat: `extrapolated` и confidence.
- Meter/downbeat: confidence, низкая на неоднозначном материале.
- Секции: низкая confidence.
- UI показывает «MIXED / CHANGE SUSPECTED», а не фиктивный стабильный BPM.

## 11. Ограничения текущего этапа

- Моно-даунмикс; стерео-панорама не анализируется.
- Темп-приор 120 BPM может ошибаться на экзотических темпах; альтернативы
  доступны, `preferredBpm` настраивается.
- Размер такта оценивается эвристически (2/3/4), фаза downbeat может быть
  неоднозначной на равномерном пульсе.
- Изменение темпа всегда показывается как возможное, а не доказанное.
- Скорость воспроизведения в демо — линейный resampler (меняется питч), не
  time-stretch.
- Latency оценивается по периодам устройства; в UI есть sync trim ±150 мс.
- Нет Android/iOS сборки, видео, эффектов и Telegram-интеграции.
- BG Motion 3.1 поддерживает VRM 0.x humanoid; VRM 1.0, morph/blink, spring
  bones и floor collision не входят в текущий этап.
- In-memory decoder ограничен 1 GiB; для очень длинных файлов нужен стриминговый
  анализ (следующий этап).


## BG Motion 3.2 additions

BG Motion 3.2 adds three stages after the 3.1 clip sampler and before skinning:

1. composeMotion() applies independent motion primitives on masked body regions with priority, contact and support-foot checks.
2. HumanoidRetargeter::applyClip() applies detailed per-finger hand poses and toe roll in addition to the core humanoid and foot IK solve.
3. SecondaryDynamics simulates VRM 0.x spring chains (hair, coat/skirt, supported soft-tissue chains) on the final retargeted node globals, then the renderer builds skinning matrices.

The musical chain (BG Beat -> BG Sync -> BG Motion) is unchanged. Procedural choreography bakes a model-independent gmotion.clip v2, so runtime sampling remains a pure function of musical time. See docs/BG_MOTION_3_2.md.

## BG Vox (P1 Enhance)

`bgmedia_vox` — отдельная библиотека (`BGMEDIA_BUILD_VOX`, по умолчанию ON), не
зависящая от `bgmedia_core`: офлайн-улучшение голоса из готового PCM
(fail-open, без работы в realtime-потоке). Хост владеет записью, Opus и UI.
Подробности и контракт: [BG_VOX.md](BG_VOX.md).
