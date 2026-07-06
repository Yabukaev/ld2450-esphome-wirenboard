# Заведение в Яндекс Алису (через wb-mqtt-alice-client)

Предполагается, что на контроллере Wiren Board уже установлен и настроен
пакет `wb-mqtt-alice` (штатная интеграция WB с Яндекс Алисой) и устройство
уже привязано к аккаунту Яндекса через приложение «Дом с Алисой». Здесь —
только про то, как завести в неё конкретно карточку датчика присутствия.

## Железное правило

**Конфиг Alice-клиента (`/etc/wb-mqtt-alice-devices.conf`) никогда не
редактируется файлом напрямую** — он молча перезатирается сервисом. Всё
только через REST API на самом контроллере (порт `:8011`, слушает только
localhost — выполнять команды по SSH на самой WB, не снаружи):

```bash
GET    http://127.0.0.1:8011/integrations/alice           # дамп всей конфигурации (rooms+devices)
POST   http://127.0.0.1:8011/integrations/alice/device    # создать устройство
PUT    http://127.0.0.1:8011/integrations/alice/device/{id}
DELETE http://127.0.0.1:8011/integrations/alice/device/{id}
```

## 1. Собрать реальную карту контролов устройства

Не доверяйте документации/памяти — датчик мог быть перепрошит, топики могли
поменяться. Смотрите вживую:

```bash
mosquitto_sub -t '/devices/hsens-beta01/controls/+' -v -C 30 -W 5
```

Для карточки «кто-то дома» нужен только один control — `home` (switch,
readonly, boolean `1`/`0`).

## 2. Узнать ID нужной комнаты

```bash
curl -s http://127.0.0.1:8011/integrations/alice | python3 -m json.tool | less
```

В корне JSON — `rooms` (id → название + список устройств в ней) и `devices`
(id → полное описание карточки). Возьмите `id` нужной комнаты из `rooms`.

## 3. Собрать JSON карточки

Присутствие лучше всего ложится на `devices.properties.event` с instance
`motion` — single-topic-паттерн (как у датчиков протечки): boolean 1/0 на
одном топике автоматически конвертируется в `detected`/`not_detected`.

```json
{
  "name": "Датчик присутствия",
  "room_id": "<ROOM_ID>",
  "type": "devices.types.sensor.motion",
  "capabilities": [],
  "properties": [
    {
      "type": "devices.properties.event",
      "mqtt": "hsens-beta01/home",
      "parameters": { "instance": "motion", "value": "state.detected" },
      "retrievable": false,
      "reportable": true
    }
  ]
}
```

Важно про `name`: Яндекс принимает **только кириллицу и цифры, без
пунктуации** (дефис/тире тоже нельзя) — `"Кто-то дома"` будет отброшено
валидатором с ошибкой `must be in Cyrillic, without punctuation`, а вот
`"Кто дома"` или `"Датчик присутствия"` — пройдут.

## 4. Применить

```bash
curl -s -X POST -H 'Content-Type: application/json' \
  --data-binary @device.json \
  http://127.0.0.1:8011/integrations/alice/device
```

Ответ — JSON с присвоенным `id` устройства (пригодится для последующих
`PUT`/`DELETE`). Каждый вызов POST/PUT/DELETE перезапускает
`wb-mqtt-alice-client` — это нормально, но группируйте правки, чтобы не
дёргать сервис лишний раз.

## 5. Проверить, что не сломалось

```bash
journalctl -u wb-mqtt-alice-client --since '2 min ago' | grep -iE 'error|unreachable|killed|invalid_'
```

Пусто — значит применилось чисто.

## 6. Проверить вживую

```bash
mosquitto_pub -t /devices/hsens-beta01/controls/home -r -m 0
# подождать секунду
mosquitto_pub -t /devices/hsens-beta01/controls/home -r -m 1
```

Если реальный датчик работает — эти команды всё равно скоро перезапишутся
его собственными обновлениями (он публикует retained сам), так что тестовое
переключение безопасно и не оставит след.

Голосовой тест и проверку в приложении «Дом с Алисой» может сделать только
владелец аккаунта — у ассистента, настраивающего интеграцию, доступа к
аккаунту нет.

## Почему нет счётчика «количество людей»

Яндекс Smart Home не имеет типа свойства под число людей/целей. Полный
список числовых (`devices.properties.float`) instance на момент написания:
`amperage, battery_level, co2_level, electricity_meter, food_level,
gas_meter, heat_meter, humidity, illumination, meter, pm1_density,
pm2.5_density, pm10_density, power, pressure, temperature, tvoc, voltage,
water_level, water_meter` — счётчика целей/людей там нет. Технически можно
натянуть `targets` датчика на любой из этих instance (например `co2_level`,
единственный с единицей `ppm`), но подпись в приложении будет врать
(«CO2: N ppm» вместо количества людей) — решение через специальный "хак"
делать только по явному запросу, взвесив, что подпись будет вводить в
заблуждение.

## Смена типа устройства

Если после создания карточки захотите сменить `type` (например, на другую
иконку) — простая замена в конфиге через `PUT` **не долетает до Яндекса**:
тип фиксируется в момент первого обнаружения устройства аккаунтом. Чтобы
применить новый тип: удалить карточку в приложении «Дом с Алисой» → нажать
«Обновить список устройств» → она найдётся заново уже с новым типом.
