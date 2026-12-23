# Changelog

Every ELF is `dist/AnyPad-PS4-<version>.elf`. The version is set in
`src/version.h` and is also in the first line of the log, in the start-up
notification, on the web page, and in the binary
(`strings AnyPad-PS4-*.elf | grep anypad-version`).

AnyPad PS4 is a port of [AnyPad PS5](https://codeberg.org/elmonomalva0/Any-Pad-ps5)
by elmonomalvad0. The history of AnyPad PS5 (0.1 to 0.9.5-beta) is in that
project and in this repository's git history.

## 0.3.3-beta

The first three changes are Zirden14's (#5, #6, #7) and the rumble follows their #8; they tried theirs on a PS4 with firmware 14.00. This build itself has not been on a console yet.
Los tres primeros cambios son de Zirden14 (#5, #6, #7) y la vibración sigue su #8; probó los suyos en una PS4 con firmware 14.00. Esta versión en sí aún no ha pasado por una consola.

- Generic HID: a device whose descriptor names a mouse or a keyboard and no game controller is not taken for a pad.
  HID genérico: un dispositivo cuyo descriptor indica un ratón o un teclado y ningún mando no se toma por un mando.
- USB: a device left alone is looked at again when it comes back at the same address with other ids (2.4 GHz receivers that change when their pad is turned on).
  USB: un dispositivo descartado se vuelve a examinar si reaparece en la misma dirección con otros ids (receptores de 2,4 GHz que cambian al encender su mando).
- USB: a pad that sent a report while the console was settling gets its virtual pad when the settling ends, without waiting for the next report.
  USB: un mando que envió un informe mientras la consola se asentaba recibe su mando virtual al terminar la espera, sin esperar al siguiente informe.
- Rumble for Xbox 360 (XInput) pads by USB, which 0.3.2-beta left out. The motors of a USB pad are stopped when AnyPad lets it go.
  Vibración en los mandos Xbox 360 (XInput) por USB, que la 0.3.2-beta dejaba fuera. Los motores de un mando USB se paran cuando AnyPad lo suelta.
- Firmwares 14.02 and 14.04: built with the payload SDK that knows them. Not tried on those firmwares.
  Firmwares 14.02 y 14.04: compilado con el SDK que los conoce. Sin probar en esos firmwares.

## 0.3.2-beta (16 November 2026 / 16 de noviembre de 2026)

- **The allowlist patch puts one id in all six comparisons.** The list cycled the family's ids through the six sites, so half of the checks asked for an Edge and refused the DualSense (the Switch Pro never broke: its family has one id). Now the id the pad connects with is written in the six sites (`bt_patch_id()`), registration stops at the first id that answers, and the next id is offered every fourth retry. Tried on a 13.52: the DualSense attaches again, and rumble and the light bar go through `/api/bt/test` (`POST /api/bt/test?strong=&weak=&r=&g=&b=&ms=`).
  **El parche del allowlist pone un solo id en las seis comparaciones.** La lista ciclaba los ids de la familia por los seis sitios, así que la mitad de las comprobaciones pedían un Edge y rechazaban el DualSense (el Switch Pro nunca se rompió: su familia tiene un solo id). Ahora el id con el que conecta el mando se escribe en los seis sitios (`bt_patch_id()`), el registro para en el primer id que responde y el siguiente id se ofrece cada cuarto reintento. Probado en 13.52: el DualSense vuelve a enganchar, y rumble y barra de luz pasan por `/api/bt/test` (`POST /api/bt/test?strong=&weak=&r=&g=&b=&ms=`).
- Console Bluetooth on more firmwares: the driver's list is at a fixed place per firmware, and there is a table for 9.00, 11.00, 12.50 and 13.52 (the first three come from OneFamily, MIT). On a firmware with no table nothing is written: the text is read once and the comparisons are logged, which is all a table needs.
  Bluetooth de la consola en más firmwares: la lista del driver está en un sitio fijo por firmware, y hay tabla para 9.00, 11.00, 12.50 y 13.52 (las tres primeras vienen de OneFamily, MIT). En un firmware sin tabla no se escribe nada: se lee el texto una vez y se anotan las comparaciones, que es lo único que hace falta para la tabla.
- The per-link output capacity also looks around the context pointer (12.50, 13.02 and 13.52 keep it in the same place), and it checks the family's ids instead of only Sony's.
  La capacidad de salida de cada enlace mira también alrededor del puntero de contexto (12.50, 13.02 y 13.52 lo guardan en el mismo sitio) y comprueba los ids de la familia, no solo los de Sony.
- **Game rumble and light bar reach the pads.** `scePadVirtualDeviceGetRemoteSetting` is asked for each virtual pad what the console wants of it, and the answer is sent to the pad that drives it: on USB by the reader thread, on Bluetooth when it changes. The Switch Pro gets Nintendo's HD rumble (report `0x10`: two bands at 160 and 320 Hz, from Linux' `hid-nintendo` encoding) and the DualSense keeps its light bar; the Bluetooth heartbeat now repeats the last ask instead of a neutral one, so a long rumble is not cut short. Not verified on a console yet.
  **El rumble y la barra de luz de los juegos llegan a los mandos.** A cada pad virtual se le pregunta con `scePadVirtualDeviceGetRemoteSetting` qué quiere la consola de él, y la respuesta va al mando que lo lleva: en USB desde el hilo lector, en Bluetooth cuando cambia. El Switch Pro usa el HD rumble de Nintendo (informe `0x10`: dos bandas a 160 y 320 Hz, con la codificación de `hid-nintendo` de Linux) y el DualSense conserva su barra de luz; el latido de Bluetooth repite ahora lo último pedido en vez de un neutro, para no cortar un rumble largo. Aún sin probar en consola.

## 0.2.2-beta (31 October 2026 / 31 de octubre de 2026)

- **A virtual pad is identified with PS4Mount loaded too.** GoldHEN's log server hands its lines to one reader, and PS4Mount keeps the kernel log: the `DEVICE_ADDED` line of the pad never arrived and the pad was left unidentified (`0 candidates`). When no device line comes in the first second of an identification, `/dev/klog` is opened as well and both are read, for the rest of that identification only.
  **Un pad virtual se identifica también con PS4Mount cargado.** El servidor de log de GoldHEN entrega sus líneas a un solo lector y PS4Mount se queda con el log del kernel: la línea `DEVICE_ADDED` del pad nunca llegaba y el pad quedaba sin identificar (`0 candidates`). Si en el primer segundo de una identificación no llega la línea del dispositivo, se abre también `/dev/klog` y se leen los dos, solo durante esa identificación.

## 0.3.1-beta (8 November 2026 / 8 noviembre de 2026)

- The menu picks which pads the console's Bluetooth is asked for: **DualSense** or **Switch Pro**, next to the option. Changing it while the option is on restarts the module with the new pads.
  El menú elige qué mandos se le piden al Bluetooth de la consola: **DualSense** o **Switch Pro**, al lado de la opción. Cambiarlo con la opción encendida reinicia el módulo con los nuevos mandos.
- **A Switch Pro Controller over the console's own Bluetooth**, with the same menu option (firmware 13.52). It shows up as `Switch Pro (Bluetooth)`: sticks, d-pad, buttons and triggers, with the buttons where a PlayStation pad has them (A is the cross). Tried on a PS4. The pads are chosen in families: the driver's list has room for six ids, and one family runs at a time (`/data/anypad/bt` holds its name; `sony` is the default). No rumble or light bar for it yet.
  **Un Switch Pro por el Bluetooth de la propia consola**, con la misma opción del menú (firmware 13.52). Aparece como `Switch Pro (Bluetooth)`: sticks, cruceta, botones y gatillos, con los botones donde los tiene un mando de PlayStation (A es la cruz). Probado en una PS4. Los mandos se eligen por familias: la lista del driver tiene sitio para seis identificadores y solo corre una familia a la vez (`/data/anypad/bt` lleva su nombre; `sony` es la de por defecto). Aún sin rumble ni barra de luz.
- Fixed: the Bluetooth allowlist was always patched with the DualSense's id, whatever pad had been asked for, so any other pad was dropped by the driver (`register ... No such file or directory`).
  Corregido: el allowlist de Bluetooth se parcheaba siempre con el id del DualSense, fuera cual fuera el mando pedido, así que el driver tiraba cualquier otro (`register ... No such file or directory`).
- The virtual pad behind a Bluetooth controller is fed every 16 ms even when the pad sends nothing, because some pads only send a report when something changes.
  El pad virtual de un mando Bluetooth se alimenta cada 16 ms aunque el mando no envíe nada, porque algunos solo mandan un informe cuando cambia algo.

## 0.3.0-beta (8 November 2026 / 8 noviembre de 2026)

- A DualSense (or Edge) over the console's own Bluetooth, as an option in the menu: AnyPad patches the Bluetooth driver's allowlist while it runs, registers the controller, raises its link's output capacity and feeds a virtual DualShock 4. Tried on a PS4 (13.52): sticks, buttons, touchpad, light bar and player LED, and the console sees a DualShock 4. Rumble from games does not reach it yet. Do not use it together with OneFamily. Firmware 13.52 only.
  Un DualSense (o Edge) por el Bluetooth de la propia consola, como opción del menú: AnyPad parchea el allowlist del driver de Bluetooth mientras está en marcha, registra el mando, sube la capacidad de salida de su enlace y alimenta un DualShock 4 virtual. Probado en una PS4 (13.52): sticks, botones, panel táctil, barra de luz y LED de jugador, y la consola lo ve como DualShock 4. El rumble de los juegos aún no llega. No se debe usar a la vez que OneFamily. Solo firmware 13.52.
- A new icon of its own (in the media row and the README), instead of a photo of Sony's controller; the README says the project is unofficial.
  Un icono propio (en la fila de multimedia y el README), en vez de una foto del mando de Sony; el README dice que el proyecto no es oficial.
- Every release also brings the same file as `.bin`, for Payload Guest, which only lists `.bin` payloads.
  Cada versión trae también el mismo archivo como `.bin`, para Payload Guest, que solo muestra payloads `.bin`.

## 0.2.1-beta (18 October 2026 / 18 octubre 2026)

- DualShock 3: Select is SHARE, the button in its place on the DualShock 4 (in 0.2.0-beta it was the touchpad).
  DualShock 3: Select es SHARE, el botón que ocupa su lugar en el DualShock 4 (en la 0.2.0-beta era el panel táctil).

## 0.2.0-beta (18 October 2026 / 18 octubre 2026)

- The DualShock 3 (PS3) by USB. It was left to the console with Sony's other pads, but the PS4 does not take it, so it did nothing. It is woken with its feature report 0xF2, read as report 0x01 (Select is the touchpad, L2 and R2 analog) and its player LED lit. Not yet tried with a real one.
  El DualShock 3 (PS3) por USB. Se dejaba a la consola con los demás mandos de Sony, pero la PS4 no lo admite, así que no hacía nada. Se despierta con su informe 0xF2, se lee su informe 0x01 (Select es el panel, L2 y R2 analógicos) y se enciende su LED de jugador. Aún sin probar con uno real.
- The network controller's page has a touch area that acts as the DualShock 4's touchpad: one or two fingers, each a new contact as the pad numbers them, and a button to press the touchpad. It goes to the first controller in the phone's list.
  La página del mando por red tiene una zona táctil que hace de panel del DualShock 4: uno o dos dedos, cada uno un contacto nuevo como los numera el mando, y un botón para pulsar el panel. Va al primer mando de la lista del móvil.
- The touchpad's click over the network: a PlayStation controller's touchpad button (its SHARE stays SHARE), and the View button of the others, as by USB. Before, the network controller had no way to press it.
  La pulsación del panel por red: el botón del panel de un mando de PlayStation (su SHARE sigue siendo SHARE), y el View de los demás, como por USB. Antes el mando por red no tenía forma de pulsarlo.
- Touches keep their contact id from the controller to the virtual pad (they were numbered 0 and 1 by position).
  Los toques conservan su número de contacto desde el mando hasta el mando virtual (antes se numeraban 0 y 1 por posición).
- When the menu's or the network controller's port is taken by another program, AnyPad keeps trying every 5 s but says so once in the log, and again when it works, instead of one or two lines every 5 s that pushed everything else out of the log.
  Cuando otro programa ocupa el puerto del menú o del mando por red, AnyPad lo sigue intentando cada 5 s pero lo dice una vez en el log, y otra cuando funciona, en vez de una o dos líneas cada 5 s que echaban todo lo demás del log.

## 0.1.1-beta (18 October 2026 / 18 octubre 2026)

- When the network changes (the console gets another address, the cable or Wi-Fi comes back), the network controller is served again too, not only the menu, and both are checked every 5 s to really answer: the console can leave a listener dead with AnyPad still running. The notification of a new address gives both addresses.
  Cuando cambia la red (la consola recibe otra dirección, vuelve el cable o el Wi-Fi), también se vuelve a servir el mando por red, no solo el menú, y cada 5 s se comprueba que los dos responden de verdad: la consola puede dejar muerto un servidor con AnyPad en marcha. La notificación de dirección nueva da las dos direcciones.
- The network controller's page gives up on a connection that does not open in 4 s and tries again. After the console's network came back, one controller took a minute to come back: a connection tried while the console had no network hung for that long, and browsers open one connection to an address at a time. Now they come back within seconds.
  La página del mando por red abandona una conexión que no se abre en 4 s y lo vuelve a intentar. Al volver la red de la consola, un mando tardaba un minuto en volver: una conexión intentada mientras la consola no tenía red se quedaba colgada ese tiempo, y los navegadores abren una conexión a la vez hacia una dirección. Ahora vuelven en segundos.
- When none of its controllers has reached the console for 15 s, the network controller's page says so and offers a box for the console's new IP (the one in the notification), which opens the page there. It cannot find the new address by itself.
  Cuando ninguno de sus mandos llega a la consola en 15 s, la página del mando por red lo dice y ofrece una casilla para la IP nueva de la consola (la de la notificación), que abre la página ahí. No puede encontrar la dirección nueva por sí sola.
- README: download from Releases and copy to `/data/payloads`; troubleshooting (same network, the console's IP changing, the controller limit).
  README: descargar de Releases y copiar en `/data/payloads`; problemas frecuentes (misma red, cambio de IP de la consola, límite de mandos).

## 0.1.0-beta (18 October 2026 / 18 octubre 2026) — the PS4 port / el port a PS4

**Controllers / Mandos**

- USB controllers through `libSceUsbd` (the PS4 has no ugen nodes): Xbox 360 (XInput), Xbox One (GIP) and HID, one reader thread per pad. The system driver holding the interface is detached first: that is what made the console see a pad as a headset or a keyboard.
  Mandos USB con `libSceUsbd` (la PS4 no tiene nodos ugen): Xbox 360 (XInput), Xbox One (GIP) y HID, un hilo lector por mando. Antes se suelta el driver del sistema que tenía la interfaz: por eso la consola veía un mando como auriculares o como teclado.
- Each controller becomes a virtual DualShock 4 (device type 1), created with its first report. It is not bound to a user (`sceMbusBindDeviceWithUserId` faults on the PS4): the console asks who is using it.
  Cada mando es un DualShock 4 virtual (tipo 1), creado con su primer informe. No se asigna a un usuario (`sceMbusBindDeviceWithUserId` falla en PS4): la consola pregunta quién lo usa.
- GameSir profile (report `0x05`) for the Kaleid Flux; Switch Pro over USB with its handshake and a keep-alive every 500 ms (the GameSir G8 Plus in Switch mode dropped every 10–25 s without it).
  Perfil GameSir (informe `0x05`) para el Kaleid Flux; Switch Pro por USB con su handshake y un keep-alive cada 500 ms (el GameSir G8 Plus en modo Switch se caía cada 10–25 s sin él).
- Virtual pads are asked for 2.5 s apart, and their kernel log line is waited for up to 10 s. Asked a few ms after the previous one, a device was made but its line never came; asked again, the first stayed on the console as a pad nobody drives, and the console waited on it to say who is using it ("cannot connect any more controllers").
  Los mandos virtuales se piden con 2,5 s de separación, y su línea del log del kernel se espera hasta 10 s. Pedido a pocos ms del anterior, el dispositivo se creaba pero su línea no llegaba; al pedirlo otra vez, el primero se quedaba en la consola como un mando que nadie maneja, y la consola esperaba a que dijera quién lo usa («no se pueden conectar más mandos»).
- Sony's own controllers are left to the console, which keeps them for itself.
  Los mandos de Sony se dejan a la consola, que se los reserva.

**Network controller / Mando por red**

- A phone or PC on the local network opens `http://<ip>:8096/`; its browser reads a controller (plugged in, or paired to the phone by Bluetooth) and sends it over a WebSocket. Each client drives a virtual pad. Local network only. Several controllers on one phone: the page opens one connection per controller, so each is a virtual pad of its own, shown in the menu by the name its browser gives it. The page keeps the phone's screen awake. The idea comes from [Control4Free](https://github.com/MoHadiShibli/Control4Free).
  Un móvil o PC en la red local abre `http://<ip>:8096/`; su navegador lee un mando (conectado, o emparejado con el móvil por Bluetooth) y lo envía por WebSocket. Cada cliente maneja un mando virtual. Solo red local. Varios mandos en un mismo móvil: la página abre una conexión por mando, así que cada uno es un mando virtual distinto, que el menú muestra con el nombre que le da su navegador. La página mantiene encendida la pantalla del móvil. La idea viene de Control4Free.

**PS4 only / Solo PS4**

- Removed what only served the PS5: the Bluetooth stack (pairing, reconnection, L2CAP, SDP, HID, LE and its cryptography, the HCI transport over the shared chip), the PS5 build and its ugen USB path, the console hotkey and `config.ini`, and «Configure PS». Files and names are `ps4_*`.
  Se quitó lo que solo servía en PS5: la pila Bluetooth (emparejado, reconexión, L2CAP, SDP, HID, LE y su criptografía, el transporte HCI por el chip compartido), el build de PS5 y su camino USB por ugen, el atajo de consola y `config.ini`, y «Configurar PS». Los ficheros y nombres son `ps4_*`.
- The menu shows the USB and network controllers live, the network controller's address and **Press PS** per controller; the pairing pages are gone.
  El menú muestra en vivo los mandos USB y de red, la dirección del mando por red y **Pulsar PS** por mando; las páginas de emparejado ya no están.
- The link stubs for `libSceUsbd` and `libSceMbus` are part of the repository (`tools/sce_stubs/`) and the build makes them; `make ps4` and the Docker script share `ps4.mk`.
  Los stubs de enlace de `libSceUsbd` y `libSceMbus` forman parte del repositorio (`tools/sce_stubs/`) y el build los compila; `make ps4` y el script de Docker comparten `ps4.mk`.
