# Indiana Jones and the Infernal Machine (N64) → Dreamcast: plan de port

Base: `n64-ijim-decomp` (commit `34562e9`), 23/12/2026.
Marcas: **[M]** medido o leído en el código, **[H]** hipótesis por comprobar.

## 1. Decisión

**Port nativo desde la decomp en C, con renderer PVR propio.** Ni recompilación
estática (`recomp/`) ni demake como `rs2dc`.

- La decomp está completa: 2.439 funciones en 252 archivos C. **[M]**
- **250 de los 252 archivos ya compilan con `sh-elf-gcc` 13.2 (`-m4-single -O2`)
  sin modificarlos.** Suman 762 KB, con libultra y zlib incluidos. **[M]**
  - Falla `vi_fb_mode.c`: choque de tipos `uint32_t` / `unsigned int`, trivial.
  - Falla `libultra/libc/xprintf.c`: el `pc_port` también lo excluye.
- La N64 y el SH4 son de 32 bits: las estructuras miden lo mismo y sobra casi todo
  el trabajo LP64 del `pc_port`.
- El SH4 es little-endian, como el PC: la conversión de datos big-endian del
  `pc_port` (`pc_asset_endian.c`, `pc_data_layout_table.c`) se reutiliza.
- De 1.496 símbolos externos que piden los objetos, solo **92** no están en las
  tablas del `pc_port` (`data_symbols.S`, `fn_aliases.ld`). Son rutinas ASM ya
  reescritas en C, SO, libc y libgcc. **[M]**

## 2. Qué falta para empezar

| Falta | Para qué | Estado |
|---|---|---|
| ROM USA `.z64` (MD5 `70de1eab508596b6bbefd168b5d07194`) | Datos del juego | **Ya está.** Venía con los bytes intercambiados; copia convertida y verificada en `rom/ijim_usa.z64`. **[M]** |
| Docker / WSL / Linux | Solo para reconstruir la ROM idéntica | No instalados. **No hacen falta**: `pc_embedded_meta.c` ya trae la tabla de secciones y funciones |

Ya está en el disco: DreamSDK (sh-elf-gcc 13.2, KOS, mkisofs), MinGW gcc 15.1 y
CMake 4.0 para herramientas de PC, `D:\FlycastTest`, `D:\FlycastAlign`.
El PC tiene 2 núcleos: compilar con `-j2`.

## 3. Reglas (las de tus otros ports)

1. Pruebas en Flycast **ocultas, sin sonido, MMU estricta**, capturas con F12. Solo
   cuando las pidas o una fase las necesite.
2. Backend PVR directo de KOS, sin GLdc.
3. Código caliente en ASM SH4, con referencia en C y test de equivalencia. No se
   descarta ni se revierte una optimización por lo que mida Flycast; solo por errores.
4. Niebla y distancia de dibujo **iguales al original**.
5. Copiar el método del original (aquí, el código N64) antes de inventar.
6. Nada con copyright en git: ni ROM, ni datos convertidos, ni CDIs.
7. El parseo pesado se hace en el PC; la consola carga formatos listos.

## 4. Arquitectura

Todo lo nuevo en `dc_port/`, al lado de `pc_port/`, en una rama `dreamcast`.

```
ROM ─► tools/dc (PC) ─► gamedata.S + packs por nivel + AICA ADPCM ─► CDI
                              │
decomp C (Sith, IA, COG, UI, MusyX secuenciador)
      │ GPU: display lists   │ sonido: hw*        │ SO: osRecvMesg…   │ lecturas
      ▼                      ▼                    ▼                   ▼
  dc_naboo → PVR          AICA 64 voces       hilos KOS          caché en RAM
```

### 4.1 Memoria y direcciones
- El juego referencia sus variables por dirección fija: `0x4004xxxx`–`0x40081D4C`
  (~250 KB) y `0x410B49D0`–`0x410BE618` (~40 KB). **[M]**
- Solución: un script de PC genera `gamedata.S` con la `.data` de la ROM ya en
  little-endian y cada símbolo como etiqueta normal. El enlazador la ubica; sin MMU.
- Los punteros dentro de esos datos salen de los 529 `relocs` de
  `rom_extract_manifest.json`. No se adivinan por rango: `0x4004xxxx` también es un
  `float` válido (~2,07). **[H]** Falta comprobar que los 529 cubran también los
  punteros a datos.
- Las display lists guardan punteros con `& 0xFFFFFF`. La RAM de Dreamcast
  (`0x8C000000`, 16 MB) cabe justo en 24 bits: se recupera con `0x8C000000 | x`.
- `mode_launch.c` reparte la RAM con topes fijos (`0x80400000`): se cambia por una
  arena reservada con `memalign`.

| Uso de los 16 MB **[H]** | MB |
|---|---|
| KOS + ejecutable + datos fijos | ~2 |
| Arena del juego (4 MB en N64 básica, framebuffers incluidos) | 4 |
| Listas de vértices PVR y lotes convertidos | ~2 |
| Datos comunes + nivel actual + siguiente (4.3) | ~5,5 de ~7 libres |

### 4.2 Gráficos: el trabajo principal
El juego arma display lists de un microcódigo propio de Factor 5 ("Naboo").
Semántica ya descifrada en `pc_port/patches/rt64_render.patch` (2.118 líneas).

1. **Paso A, intérprete C** (`dc_naboo.c`): recorre las listas y emite a PVR. Pasa
   todo por un solo lugar: mundo, personajes, HUD, menús, partículas.
2. **Paso B, lotes cacheados**: `bucket_record_emit` arma la lista de cada objeto una
   vez y la guarda en él (`opaque_chunk_head`, `xlu_chunk_head`). **[M]** Al crearla se
   convierte a vértices PVR y luego solo se transforma y envía. Se libera donde el
   juego libera la lista. **[H]** Falta confirmar todos los puntos de liberación.
3. **Paso C, ASM**: transformación (`ftrv`), luces (`fipr`), recorte cercano y envío.
   Punto de partida: `trx2-dc/src/platform/dreamcast/render/*_sh4.S`.

| N64 | PVR |
|---|---|
| Opaco / alpha test / translúcido | Listas OP / PT / TR |
| CI4, CI8 con paleta RGBA16 | PAL4 / PAL8 (1.024 colores en total) o ARGB1555 si se agotan |
| I, IA | ARGB4444 |
| Combiner de 2 ciclos | MODULATE + color offset; dos pasadas solo si hace falta |
| Niebla por vértice | Color offset, con la misma fórmula que el original |
| Clamp / mirror / repetir | Bits de UV del PVR (textura en potencia de 2) |
| Leer el framebuffer (pausa, inventario) | Render a textura |

Texturas: caché en VRAM enganchada a `coldtbl_tex.c`, que ya lleva alta, uso y
expulsión. VQ precalculado en el PC solo si falta VRAM.

### 4.3 Carga y streaming: todo por adelantado
**Objetivo: ninguna lectura de disco que el jugador note.** El juego lee trozos pequeños
del cartucho en plena partida (salas, visibilidad, animaciones, COG); en GD-ROM cada
búsqueda cuesta decenas de milisegundos o más, así que esas lecturas no pueden ir al disco.

Tamaños sacados de la ROM (`rom/n64fs.py`): **[M]**

| Datos | Tamaño | Dónde viven |
|---|---|---|
| Comunes: geometría de objetos `ogeo`, `keys`, `cogs`, `coll`, `koff`, `tmpl`, `toff` | 3,8 MB | RAM, siempre |
| Lo que cada nivel lee en partida (`gsrf`, `pnts`, `pvsd`) | 0,09–0,62 MB | RAM, nivel actual |
| Un nivel entero, comprimido | 0,16–0,93 MB (`l12`) | RAM, nivel **siguiente** |
| Texturas `text`, de todos los niveles | 6,5 MB | VRAM, solo las del nivel |
| Muestras de sonido `samp` | 7,1 MB | RAM del AICA (2 MB), solo las del nivel |
| Voces `mort` | 4,0 MB | Disco, con lectura anticipada |

- **En partida: cero búsquedas** para salas, scripts y animaciones. Comunes + nivel actual
  + siguiente suman como mucho ~5,4 MB. `rom_block_read_wait` y `drive_ring_post_read`
  pasan a copiar desde RAM, sin tocar la lógica del juego.
- **Entre niveles:** un hilo de baja prioridad lee el nivel siguiente mientras se juega el
  actual, en trozos pequeños. Al cambiar solo queda armarlo.
- **Texturas y sonidos del siguiente:** se adelantan a la RAM libre y se suben en el
  cambio. **[H]** Cuánto ocupa el juego de cada nivel se mide en la fase 1; si no entra
  todo, se adelanta primero lo que se ve desde el punto de entrada.
- **Formato:** texturas ya en formato PVR y datos ya en little-endian desde el PC.
- **Una sola cola de disco:** primero voces, después precarga. Voz con doble búfer; las que
  dispara un script se adelantan al cargar el nivel.
- **Orden en el CDI:** cada nivel contiguo y seguido del siguiente (`disc_sort.sh` de TRX).
- **Donde sí habrá espera:** arranque (los 3,8 MB comunes, tapados por los logos) y saltos
  que no se pueden prever, como cargar una partida de otro nivel. Meta: menos de 2 s. **[H]**
- El armado del nivel también cuesta CPU: en TRX fue más de la mitad de la carga
  (`TAREAS.md` 86). Se mide aparte del disco.

### 4.4 Sonido
- Se conserva el secuenciador MusyX en C (`seq.c`, `synth*.c`).
- Se corta en `hw_init.c` (`hwStart`, `hwSetPitch`, `hwKeyOff`, `hwSetADSR`…): cada voz
  MusyX (máximo 32) pasa a un canal AICA. Así el SH4 no mezcla.
- Muestras: ADPCM de N64 → Yamaha ADPCM en el PC (`wav2adpcm`, como `rs2dc`).
- Voces GSM: decodificadas en el PC a ADPCM, en streaming.
- Se pierde la reverb por software de MusyX; se evalúa al final.

### 4.5 Modos gráficos (como en Tomb Raider)

| Modo | Relieve | Sombras | Objetivo |
|---|---|---|---|
| **Gráficos** | Sí | Proyectadas suaves (Indy y hasta 4 enemigos) | 30 fps |
| **Rendimiento** | No | Volúmenes modificadores | 60 fps |
| **Original** | No | Las del juego | 30 fps |

El modo solo pone valores por defecto; cada opción se cambia aparte en el menú y se guarda
en la VMU (patrón de `dc_mode.c`).

**Por qué no todo a la vez:** en TRX, el modo con relieve y sombras a 640×480 dio 28,8 fps
de media, y el de 60 fps, 54–55 sin relieve ni sombras (Flycast). **[M]** Aquí la meta es
la misma separación; si sobra tiempo, se activan en Rendimiento.

**Relieve**
- Mapas de normales generados en el PC desde el brillo de la textura (`bump_page.h`,
  `texvq -b`), más una lista de excepciones a mano.
- Solo caras cercanas, desvanecido con la distancia. Luces: las que el juego ya pasa a
  cada malla (`light_list`, en `dl_chunk_light_chain_emit`). **[M]** Para las salas hay que
  comprobar si traen luces o solo color por vértice. **[H]**
- Riesgo: las texturas de N64 son pequeñas y el relieve puede verse a bloques. Probar con
  una sala antes de convertir todo.
- Cuesta VRAM: se reserva desde el principio en el presupuesto de texturas.

**Sombras proyectadas**
- El original dibuja una mancha (`shad_round`, `shad_square`, `shad_streak`) orientada al
  suelo con `shadow_surface_cast` (`fx/thing_shadow.c`). **[M]** Ese es el modo Original.
- Suaves: silueta desde la luz más cercana a una textura pequeña, y las caras cercanas del
  mundo se redibujan con ella encima (método `soft` de TRX, `soft_sh4.S`).
- Volúmenes: modificadores del PVR (`vol_sh4.S`), más baratos.
- Una sola pasada a textura por frame, límite ya encontrado en TRX.

### 4.6 ASM: todo lo que rinda
Regla: C de referencia + ASM + comparación automática (`DC_VERIFY` de TRX). Al ser un juego
con datos y resultados fijos, el ASM debe dar exactamente lo mismo.

| Orden | Rutinas |
|---|---|
| 1 | Transformación, luces, niebla, recorte cercano, envío por store queues |
| 2 | Visibilidad: `rle_zero_fill_writer`, recorte por portales (`sector_frustum_dl.c`) |
| 3 | Animación: mezcla de poses y matrices de huesos (`anim_channel.c`) |
| 4 | Siluetas y proyección de sombras, relieve |
| 5 | Colisión (`sithCollision`), partículas |
| 6 | Intérprete COG, física, IA; descompresión |

- El orden final lo decide el perfil, no esta tabla.
- Lo aprendido en TRX: el ASM gana en bucles sobre datos y en código con `ftrv`/`fipr`. En
  lógica con muchas ramas dio lo mismo o peor que el C (brillo del relieve: 19,9 M ciclos
  frente a 17,6 M). Ahí se guarda el ASM y se pesa en consola.
- Además del ASM: vértices ya preparados en el PC, media caché como RAM rápida, y la lógica
  en su propio hilo con el estado en doble búfer (`PLAN_60_FIJO.md` de TRX).

### 4.7 Sistema
- **Hilos:** se conserva el planificador original de libultra en C. Los hilos del juego son
  corrutinas dentro de un solo hilo de KOS; el cambio de contexto es ASM (`dc_switch.S`).
  VBlank y temporizador se entregan al rehabilitar interrupciones. Sin candados ni testigo.
- **COG:** `pc_hle_cog_vm.c` (53 opcodes, 404 verbos), cambiando direcciones fijas
  por símbolos.
- **Rutinas ASM:** versiones en C de `pc_hle_asm_rewrites.c` y `pc_hle_closure_stubs.c`.
- **Guardado (hecho, `dc_save.c`):** la EEPROM de 512 bytes es el archivo `INDY_SAVE` de la
  VMU (3 bloques). Un hilo de KOS escribe en la tarjeta para no detener el juego.
- **Guardado y carga rápidos:** como en Tomb Raider, L+R+Start guarda y L+R+Abajo carga.
  Usa la instantánea de `pc_worldsnap.c` (estado lógico, sin punteros), comprimida, en RAM
  y en `INDY_QUICK`. Sin VMU o sin sitio, dura hasta apagar. **[H]** Cuánto ocupa en una
  partida real se mide en la fase 5; si pasa de unos 100 KB comprimida, hay que recortarla.
- **Vibración** → Purupuru.
- **Mando:** faltan botones frente a la N64 (4 C, Z, L, R). Propuesta: stick = mover,
  A/B/X/Y = A, B y dos C, gatillos = Z y R, cruceta = resto de C y L. Se ajusta jugando.

## 5. Fases

Cada fase termina con algo comprobable; no se pasa a la siguiente sin eso.

| # | Trabajo | Terminado cuando |
|---|---|---|
| **0. Enlace** (sin ROM) | Rama, CMake con toolchain de `rs2dc` (`-m4-single`), arreglar `vi_fb_mode.c`, resolver los 92 símbolos, datos en cero | **HECHA (23/12/2026).** 0 símbolos pendientes; ver 5.1 |
| **1. Datos (hecha)** | Extractor en Python (base: `n64fs.py`), `gamedata.S`, packs por nivel, orden del disco, tabla de texturas y sonidos por nivel | Autotest: datos idénticos a los que produce el `pc_port`; presupuesto de RAM, VRAM y AICA cerrado para los 17 niveles |
| **2. Arranque (hecha, 23/12/2026; ver 5.2)** | Hilos, colas, heap, lecturas desde RAM, hilo de precarga, VBlank; renderer vacío | El juego llega al título y a la demo por log serie, sin excepciones con MMU estricta |
| **3. 2D** | Texturas a VRAM, rectángulos, fuentes, JPEG de fondo | Logos, título y menús correctos en captura F12 |
| **4. Mundo** | `dc_naboo`: vértices, matrices, luces, niebla, recorte, transparencias | Canyonlands (primer nivel) se ve como la referencia |
| **5. Jugable** | Personajes, partículas, sombras, HUD, inventario, mando; guardado rápido en partida, su cartel en pantalla, y que L+R+Start no llegue también al juego | Canyonlands se completa, se guarda, y un guardado rápido se recupera tras apagar |
| **6. Sonido** | MusyX → AICA, voces | Música, efectos y voces en Canyonlands |
| **7. Rendimiento** | Lotes cacheados, ASM por orden de perfil, lógica en su hilo, 60 fps | Original a 30 estables y Rendimiento a 60 en Canyonlands, con margen de 2,3× en Flycast |
| **7b. Modo Gráficos** | Sombras suaves, volúmenes, relieve, menú de modos | 30 fps con todo activado en Canyonlands; capturas de los tres modos |
| **8. Juego completo** | Los 17 niveles, vehículos, jefes, cargas seguidas | Todos cargan y se recorren; memoria plana; ninguna lectura de disco bloquea un frame; cambio de nivel < 1 s |
| **9. Consola real** | CDI para GDEMU, tiempos de carga, ajustes | Partida completa en hardware |

Las fases 3-4 (gráficos) y 6 (sonido) son independientes tras la 2.

### 5.1 Resultado de la fase 0
- `dc_port/` en la rama `dreamcast`: `tools/build.ps1` compila y arma el CDI, `tools/test.ps1`
  lo prueba en Flycast oculto y sin sonido, `tools/check_layout.py` compara estructuras.
- Memoria: programa 1,3 MB (juego 0,87 MB) + datos y arena del juego 4,0 MB (la arena
  replica los 4 MB de la N64). Quedan **10,8 MB libres** de 16.
- Probado en Flycast: prioridades, colas, registros, FPSCR, VBlank y temporizador; EEPROM y
  guardado rápido con datos de prueba, releídos de la tarjeta, 12 vueltas seguidas.
- Ninguna de las estructuras con campos de 64 bits cambia de disposición en el SH4.
- Los datos del juego están a cero: todavía no arranca nada del juego.
- Pendiente: un `ASSERT` de maple (`maple_queue.c:82`) visto una vez, tras un reinicio en
  caliente. No se repitió en arranques normales. Revisarlo antes de permitir reinicio.

### 5.2 Resultado de la fase 2
- El juego arranca, pasa logos y título y corre las 9 demos en bucle, con render y sonido vacíos.
  Sin excepciones en Flycast; título y 3 demos también con MMU encendida y con control de alineación.
- `dc_data.c`: un hilo lee el disco; en RAM caben el nivel actual y el siguiente, que se adelanta
  mientras se juega. En las demos, el paso a la siguiente bajó de 0,9-3 s a 137 ms y 5 ms.
  La primera demo tras el título espera 3 s: ahí se tiene adelantado el nivel 0, no la demo.
- Los originales esperan al hardware en bucles cerrados: aquí deben llamar a `dc_spin()`.
- Lo que el juego descomprime en marcha (mallas, SithThing) llega en big-endian: `dc_swap16`,
  `dc_swap_thing` (igualado en el PC con el del `pc_port`).
- Pruebas: `test.ps1` (autopruebas), opción `IJIM_STRICT` (MMU). Si el juego deja de dar cuadros 6 s,
  `dc_watch` vuelca los hilos y `hilos.py` les pone nombre.
- Sin probar: partida normal con mando, paso de un nivel jugado al siguiente, consola real.

### 5.3 Sonido (fase 6), unido el 23/12/2026
- `dc_snd.c` reemplaza el mezclador de MusyX: música, efectos y voces por el AICA en título y demos.
  Comprobado solo por registro (canales que avanzan, 0 notas sin muestra); nadie lo escuchó todavía.
- Sin excepciones con MMU encendida y con control de alineación (título y primeras demos).
- RAM del AICA: cada nivel cabe con una de sus canciones. El 11 queda con 9 KB libres.
- 33 muestras de canciones bajaron de frecuencia para caber.
- Con sonido, el paso entre las primeras demos sube de 137 a 650 ms y de 5 a 180 ms: revisar en la fase 8.
- Falta: reverberación, comparar volumen y envolventes con la N64, consola real.
- Para rehacer datos: `convert_sound.py` y despues `make_disc.py`. Registro: opcion `DC_SND_LOG`.

### 5.4 Render (fases 3 y 4, en curso), unido el 23/12/2026
- `dc_naboo.c` (listas del RSP a PVR) y `dc_tex.c` (VRAM). Se ven logos, titulo y demos.
- Las 9 demos pasan con MMU encendida y con control de alineacion.
- Dos fallos propios de esta consola, corregidos: las pilas de los hilos (desde 512 bytes) se
  desbordaban y pisaban variables del juego (ahora 8 KB por hilo, con marca de control; uso maximo
  medido: 2,9 KB); y el hilo de video se bloqueaba si un cuadro tardaba varios vblanks.
- Lo mas justo: VRAM en el nivel 11 (15-40 KB libres; la cache descarta y recarga). Queda por
  ajustar el bufer de vertices (2 x 512 KB; pico visto: 2805 triangulos).
- CPU de dibujar en Flycast: 4 ms en el titulo, 7-27 ms en demos, picos de 47 ms. ASM en la fase 7.
- Por corregir (fase 3): cuadrado marron tras el engranaje de LucasArts, hueco en "ST ART",
  nieve como cuadraditos. Sin comparar con la N64.
- Sin probar: menus tras el titulo, HUD, partida con mando, niveles 0, 1, 2, 8 y 13-16, consola real.

**Meta de fps:** 60 en Rendimiento, 30 en Gráficos y Original. El `pc_port` ya trae la
lógica a 60 fps (`patches/decomp/02_fps60.patch`), que duplica su coste; la alternativa es
lógica a 30 e interpolar el dibujo, como TRX. Se elige midiendo en la fase 7. El margen de
2,3× es la diferencia consola/Flycast que anotaste en `rs2dc`.

### 5.5 Estado al 23/12/2026 y pendientes

Hecho: sombras con las reglas de TRX, relieve, menú de imagen (L+R+Arriba) guardado en la VMU y ritmo de cuadros.
Especular de TRX junto al relieve (`shine_poly` en `dc_bump.c`; 0,13 ms con el relieve). Los mapas de relieve van sin costuras de giro (`unseam` en `convert_tex.py`).
Saltos (`91_saltar.patch`): START o A en aviso legal, logos, periódico y mapa; START en las escenas del nivel (la lógica corre deprisa, en negro).
Visto en el nivel 0 y desde el arranque; faltan por ver el mapa entre niveles y las escenas de los demás niveles.
Vista más pesada del nivel 0 en Flycast: 23,6 ms de trabajo por cuadro (antes 26,5). Meta: 19,6 para 30 fps en consola.
Interpolar entre pasos de lógica: aplazado. La lógica pura es 2-3 ms; el dibujo, la mayor parte.
Recorrido de los 17 niveles y prueba estricta de MMU: hechos el 24/12/2026 (5.7).

**Modo N64 original:** hecho (menú de imagen, `MODE` = `ORIGINAL N64`, 320x240). Probado en el nivel 0 y
en el inventario. Sin comparar con una N64: filtro de texturas, mezclas, niebla y bordes.

Arreglado al preparar el primer disco de prueba (`ijim_dc_prueba.cdi`): START no pasaba del título (la espera al PVR
paraba también a los hilos de fondo; ahora espera solo el principal, `dc_frame_wait`). Guardado rápido sin memoria:
ahora comprime sobre la propia copia; comprobado en el PC, **sin probar en el juego** (el usuario pidió no hacerlo aún).

Menú de imagen y sombras: su VRAM se reserva al arrancar (en plena partida no quedaba sitio). Falta verlo dentro del nivel.

### 5.6 Pruebas sin manos (24/12/2026)
Opción `IJIM_SCRIPT=<guion.h>` (`src/dc_script.c`): pulsa el mando a horas fijas y saca capturas por el
puerto serie; `tools/capturas.py registro salida.png` las arma. Compilar aparte con
`build.ps1 -Build <carpeta>`. Con la serie redirigida a un archivo es fiable; leyendo la consola de
Flycast (`run_flycast.ps1`) las capturas se atascan.

**Visto así:** menús principal, opciones y de imagen; partida nueva hasta jugar; inventario; guardado y
carga rápidos en partida (55 ms y 1,5 s; 41 bloques de VMU); modo N64; logos y demos.

**Cargas:** nivel 0, 57 ms de espera; demos, 0,05-0,5 s salvo la primera tras el título (3,4 s, porque
ahí se adelanta el nivel 0).

**Rendimiento (nivel 0, quieto, gráficos completos):** 26,1 ms de trabajo por cuadro, 30 fps en Flycast.
Lo grande: `triangles` 3,5, `walk` 1,9, `dc_shadow_tri` 1,8, `particles` + `particle_step` 2,6 ms.
La meta de consola (19,6) pide ASM en esas rutinas.

**Ensamblador de sombras y partículas (24/12/2026).**
- ASM con su C de referencia en `[selftest]` (`silueta`, `sombra`): `dc_shadow_xform`, `dc_shadow_far`,
  `dc_span_edge`, `dc_span_or` (`src/dc_geom.S`).
- `movca.l` en los vértices de sombra y de partículas que van a RAM (no al opaco, que va por las colas).
  Flycast no emula la caché: solo se verá el efecto, o un fallo, en consola.
- `particle_step`: las tablas de velocidad se eligen una vez y hay una sola multiplicación por eje
  (comparado en juego con el cálculo anterior: 0 diferencias en 2,2 millones de partículas; sigue en C).
- Medido en Flycast: 26,13 → 25,95 ms. Se quedan aunque el emulador casi no lo note.
- `triangles`: cada vértice con textura se escribe con `dc_vertex` (ASM en línea, `include/dc_geom.h`;
  prueba `vertice`), y con `movca.l` si va a RAM. En Flycast `triangles` mide 3,68 ms (antes 3,57); se
  queda, falta medirlo en consola.
- Queda en C: `particles`, `dc_shadow_tri`, `walk` y el descarte y el color de `triangles`.

**Mirado y sin cambiar:**
- Cuadrado tras el engranaje de LucasArts: es un polígono del modelo que el juego pide opaco.
- Nieve a cuadraditos: la textura de la partícula es un disco, pero su paleta no tiene colores transparentes.
- Hueco en "ST ART": es la forma de las letras.
- Reverberación: no hace falta; el juego no registra ningún efecto (`sndAddStudioCallback` sin llamadas).
- Franja oscura del nivel 0: vista el 24/12 (cuña negra en el suelo). Se dibuja en negro (con el fondo en magenta no
  sale magenta) y sigue sin sombras ni relieve; no se sabe si es del propio nivel.

**Pendiente:** pantalla negra al saltar la escena (no reproducida); terminar un nivel y pasar al siguiente;
borrar partida, créditos y tesoros (hacen falta niveles terminados); vibración, sonido de oído, vehículos,
jefes, DreamShell y consola real.

### 5.7 MMU estricta (24/12/2026)
**El Flycast normal no activa la MMU completa con KallistiOS** (solo con Windows CE): ahí `IJIM_STRICT`
no comprueba nada. Sirve el `G:\FlycastSrc\build-gdb` (lleva el cambio de `mmu.cpp`) con
`Dynarec.Enabled=yes`; verificado con una lectura de la dirección 0, que cierra el emulador con
"SH4 exception". En intérprete va lento y el guion de menús se queda en "Are you sure?" (también sin MMU).
`G:\FlycastStrictMMU` (con caché emulada) no llega a leer el disco.

**Sin fallos:** menús y partida nueva hasta el nivel 0; 5 demos (11, 3, 7, 12 y 5); los 17 niveles entrando
directo, saltando la escena, andando y con dos capturas cada uno.

**"Select Level" tardaba 22 s (corregido):** la pantalla lee 10 bytes de cada uno de los 17 niveles y aquí
cada lectura cargaba el nivel entero (los dos avisos de "sin cuadros" del nivel 9 eran eso). Ahora lee del
paquete solo ese tramo (`dc_peek`, `patches/92_niveles.patch`) y lo recuerda: 0,84 s en Flycast, con las 17
lecturas idénticas a las de antes.

**No cubierto:** accesos desalineados (falta un Flycast como `FlycastAlign`), recorrer los niveles
enteros, jefes, vehículos y consola real.

## 6. Qué se reutiliza

| De | Qué |
|---|---|
| `pc_port` | Conversión de endian, tabla de datos, COG, rutinas ASM en C, semántica Naboo, correcciones little-endian |
| `trx2-dc` (el más parecido) | `pvr.c`, ASM de transformación, luces y recorte, `vmu.c`, `dc_strict.c`, `fs_iso9660.c` por PIO, `texvq.c` |
| `car2` | `run_flycast.ps1` (oculto + F12), `bundle.py`, `cmake/DreamcastAsm.cmake`, tests C contra ASM |
| `rs2dc` | Toolchain CMake `-m4-single`, `musyx.py` (la versión GameCube es distinta: sirve de guía), `make-cdi.ps1` |

Se copia solo lo que use cada fase. `batcher.c` de TRX (16.000 líneas) no se trae
entero: está atado a su motor.

## 6b. Resultados de la fase 1

Herramientas en `dc_port/tools`, todas con `--check`: `gen_gamedata.py`, `convert_fs.py`,
`convert_tex.py`, `convert_sound.py`, `make_disc.py`. Los tres `convert_*` se ejecutan una vez;
`build.ps1` arma el disco con lo que dejen en `dc_port/build/data`.

**Disco** (`make_disc.py`): arranque, `COMMON.BIN`, `MENU.BIN`, `L00`–`L08`, `SONGS.BIN`,
`VOICE.BIN`, `L09`–`L16`. Cada nivel es un archivo que empieza por lo que no comparte con el
anterior: al avanzar se lee solo ese principio, de un tirón.

| Memoria | Resultado (17 niveles) |
|---|---|
| RAM | 11.068 KB libres; 4.175 fijos; nivel siguiente 1,2–3,1 MB; peor caso 3.453 KB libres (`l16`) |
| VRAM | 1,4–2,9 MB libres tras texturas, con 2 MB para geometría; relieve en VQ |
| AICA | Efectos del nivel 0,9–1,5 MB, siempre cargados; las muestras de la canción se cambian con ella |

**Pendiente de sonido (fase 5):** efectos + canción no entran en `l03` (faltan 10–62 KB), `l11`
(~150–162 KB) y `l13` (30 KB, solo con la del menú de opciones, 113). Salida prevista: bajar la frecuencia de las
muestras más grandes de esas canciones. Falta sumar el búfer de voces.

**Pendiente de conversión:** HUD, fondos, fuentes, cielo y modelos de menú a formato PVR; no están
en la cuenta de VRAM.

**ASM hecho** (`dc_math.S`, `dc_geom.S`; `dc_asmtest.c` lo compara con el C en cada prueba):
producto de matrices, matriz por vector, normalizar, visibilidad de salas, transformación de
vértices, luz direccional, luz puntual y color final. Aún no lo usa el renderizador (fase 4).
En consola hay que medir ciclos y vigilar que la precisión de `ftrv`/`fsrra` no altere la física.
No se pasó a ASM `quat_slerp_step`: `fsca` solo da 16 bits de ángulo y con giros pequeños falla.

**Al leer en consola (fase 2):** quitar todos los ganchos de conversión del `pc_port` menos el de
`codec_backref_decompress` (plantillas y tramos comprimidos de `ogeo`).

## 7. Riesgos, por orden

1. **Coste de CPU de los gráficos.** En N64 el RSP transforma e ilumina; aquí lo hace
   el SH4, además de la lógica. Mitigación: fase 7. Medir desde la fase 4.
2. **VRAM**: texturas, relieve y mapa de sombras comparten 8 MB con los framebuffers y las
   listas. Se mide en la fase 1; salida: VQ. (Los datos de nivel ya se sabe que entran.)
3. **Arrastre de N64 en el C**: orden de bytes o direcciones que el `pc_port` oculta con
   su espejo de memoria. Mitigación: MMU estricta desde la fase 2.
4. **Accesos desalineados**: el x86 los tolera y el SH4 no. Usar `FlycastAlign`.
5. **Materiales de 2 ciclos** sin equivalente en una pasada. Inventariarlos en la fase 4.
6. **Precisión**: el C se validó con `-fwrapv -fno-strict-aliasing`; mantener esas
   opciones. `snd_midictrl.c` va a `-O0` en el `pc_port` por una divergencia con `-O2`.

## 8. Referencia para comparar

El `pc_port` puede correr en este PC y sirve de patrón de datos y de imagen. Su README
solo documenta la compilación para Windows desde Linux; hacerlo con el MinGW de
DreamSDK está **sin probar [H]**. Si no compila, la referencia es la versión publicada
para Windows (Ziggurat64) o un emulador de N64.

## 9. Próximo paso

Fase 2: arranque del juego leyendo `COMMON.BIN` y los `.PAK` desde el disco.

### 5.8 Líneas en las uniones de texturas (24/12/2026)

Puntos oscuros donde termina un polígono: la textura se repite y el filtro lee la fila del extremo opuesto (no eran
rendijas: con el fondo en magenta no asoma, y sin bilineal siguen). `convert_tex.py` marca las texturas cuyos bordes
opuestos no encajan (bits 10 y 11 de TEX.DIR, 1.590 de 5.073) y `include/dc_st.h` no deja que un polígono que cabe en
una repetición pase del centro del último texel (estira como mucho un texel). Cuesta 0,6 ms por cuadro en el nivel 0
(a todas las texturas eran 2,4). Visto en el nivel 4; no cubre polígonos que abarcan varias repeticiones.

El recorte por sala redondeaba a casillas de 32 px perdiendo hasta 3 px por la derecha y abajo; ahora redondea
hacia fuera. La luz del encendedor solo alcanza a los objetos: el juego (N64) no da luces puntuales a las salas.
