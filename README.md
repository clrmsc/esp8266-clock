# esp8266-clock

Часы на ESP8266 (NodeMCU) и матрице MAX7219 из 4 модулей 8×8 (FC-16).

- Время по NTP, часовой пояс задаётся строкой POSIX TZ.
- Уличная температура с [Open-Meteo](https://open-meteo.com/), ключ не нужен. Город вводится названием.
- Шрифты из [U8g2](https://github.com/olikraus/u8g2/wiki/fntlistall): 21 шрифт, которые влезают в 8 px по высоте.
- Дата бегущей строкой раз в минуту, ночная яркость.
- Wi-Fi настраивается через WiFiManager: если сети нет, часы поднимают точку доступа `Clock-Setup`.
- Страница настроек: `http://clock.local/` или по IP.
- Обновление по воздуху из релизов этого репозитория: раз в сутки в 04:10, через минуту после включения и по кнопке на странице настроек.

## Подключение

| MAX7219 | NodeMCU |
|---|---|
| VCC | VIN (5 В) |
| GND | GND |
| DIN | D7 |
| CLK | D5 |
| CS  | D3 |

## Сборка и прошивка по USB

Плата: NodeMCU 1.0, Flash Size `4MB (FS:2MB OTA:~1019KB)`.
Библиотеки: MD_MAX72XX 3.5.1, U8g2 2.36.19, WiFiManager 2.0.17, ядро esp8266 3.1.2.

```bash
arduino-cli compile --fqbn esp8266:esp8266:nodemcuv2:eesz=4M2M .
arduino-cli upload --fqbn esp8266:esp8266:nodemcuv2:eesz=4M2M -p /dev/cu.usbserial-XXXX .
```

Локальная сборка имеет версию `dev`. Сама она не обновляется, только по кнопке на странице настроек.

## Выпуск обновления

```bash
git tag v1.1.0 && git push origin v1.1.0
```

GitHub Actions соберёт `firmware.bin` и `version.txt` и выложит их в релиз (`.github/workflows/release.yml`). Часы подхватят его при следующей проверке.

Без Actions релиз можно выпустить с компьютера:

```bash
./release.sh v1.1.0
```

## pin-finder

`pin-finder/` — вспомогательный скетч. Он перебирает пины, чтобы найти, куда подключены DIN, CLK и CS матрицы.
