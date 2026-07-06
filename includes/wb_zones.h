// =============================================================================
// wb_zones.h — Beta 0.1
// Динамические зоны-многоугольники LD2450, веб-конфигуратор, двойная
// видимость (Wiren Board / Home Assistant), диагностика, экспорт/импорт.
//
// Изменения относительно v4.1-wb (см. SPEC_beta01.md для полного списка):
//   - У каждой зоны и у "дома" теперь ДВА таймера, не один:
//       pre_s  (NEW) — сколько секунд цель должна непрерывно находиться в
//                зоне/поле зрения, ПРЕЖДЕ чем зона/дом перейдёт в "занято"
//                (фильтр ложных срабатываний/дребезга на срабатывание).
//                По умолчанию 0 — поведение как в v4.1 (мгновенно).
//       hold_s (было) — сколько секунд зона/дом остаётся "занято" ПОСЛЕ
//                последнего реального обнаружения (уже было, не менялось).
//     Пока зона уже "занята" (после подтверждения), она НЕ требует повторного
//     pre_s на каждый мелкий провал сигнала — только при переходе из "пусто"
//     в "занято" с нуля. Так короткие потери цели радаром не сбрасывают
//     подтверждённое присутствие, а мгновенные ложные засветки при pre_s>0
//     не долетают до WB/HA как щелчки туда-сюда.
//   - Новая страница /status — общий дашборд (дома/цели/зоны/радар живьём)
//     с навигацией на все остальные страницы, включая ESPHome (/).
//   - Диагностика радара наружу: radar_online + radar_age_s (сколько секунд
//     назад был последний реальный кадр от LD2450) — публикуются в WB.
//   - Экспорт/импорт конфигурации зон (JSON) на /general — резервная копия
//     на случай замены платы, не привязана к NVS одного конкретного чипа.
//   - Переключатель OLED (вкл/выкл) — управляется отсюда через oled_on flag,
//     сама отрисовка гасится в lambda display: в yaml.
//   - Причёсанный CSS (карточки, отступы) — HTML/JS-логика самого рисования
//     зон на холсте НЕ менялась (тот же canvas, те же id, тот же протокол
//     /zones/save), чтобы не сломать уже отработанный UX.
// =============================================================================
#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "esphome/core/hal.h"
#include "esphome/components/logger/logger.h"
#include "esphome/components/mqtt/mqtt_client.h"
#include "esphome/components/web_server_base/web_server_base.h"

#include "esp_system.h"
#include "nvs.h"
#include "nvs_flash.h"

namespace wbz {

static constexpr size_t NZONES = 10;
static constexpr size_t MAX_POINTS = 8;
static const char *const NVS_NS = "hzones";

// ------------------------------- NVS-примитивы -------------------------------
inline void ensure_nvs() {
  static bool done = false;
  if (done)
    return;
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    nvs_flash_erase();
    nvs_flash_init();
  }
  done = true;
}

inline std::string nvs_get(const char *key, const std::string &def = "") {
  ensure_nvs();
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK)
    return def;
  size_t len = 0;
  if (nvs_get_str(h, key, nullptr, &len) != ESP_OK || len == 0) {
    nvs_close(h);
    return def;
  }
  std::string val;
  val.resize(len);
  nvs_get_str(h, key, &val[0], &len);
  nvs_close(h);
  while (!val.empty() && val.back() == '\0')
    val.pop_back();
  return val;
}

inline void nvs_put(const char *key, const std::string &val) {
  ensure_nvs();
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK)
    return;
  nvs_set_str(h, key, val.c_str());
  nvs_commit(h);
  nvs_close(h);
}

inline bool nvs_get_bool_(const char *key, bool def) {
  ensure_nvs();
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK)
    return def;
  uint8_t v = def ? 1 : 0;
  esp_err_t err = nvs_get_u8(h, key, &v);
  nvs_close(h);
  if (err != ESP_OK)
    return def;
  return v != 0;
}

inline void nvs_put_bool_(const char *key, bool val) {
  ensure_nvs();
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK)
    return;
  nvs_set_u8(h, key, val ? 1 : 0);
  nvs_commit(h);
  nvs_close(h);
}

inline int nvs_get_int_(const char *key, int def) {
  std::string s = nvs_get(key, "");
  if (s.empty())
    return def;
  return atoi(s.c_str());
}

inline void nvs_put_int_(const char *key, int v) {
  char buf[16];
  snprintf(buf, sizeof(buf), "%d", v);
  nvs_put(key, buf);
}

// ------------------------------- Модель --------------------------------------
struct Pt {
  int16_t x, y;
};

struct RuntimeZone {
  std::string name;
  std::vector<Pt> pts;  // >=3 точек => зона активна
  uint16_t hold_s = 10;
  uint16_t pre_s = 0;  // NEW: подтверждение перед срабатыванием, 0 = как раньше
  bool wb_en = true;
  bool ha_en = false;
  bool excl = false;  // NEW: зона исключения — цели внутри игнорируются везде
                       // (не считаются присутствием, не публикуются, не входят
                       // в targets/target1..3), полезно против фантомных целей
                       // радара в фиксированной точке (мебель, отражение и т.п.)
  bool active() const { return pts.size() >= 3; }
};

static RuntimeZone zones[NZONES];
static bool home_wb_en = true;
static bool home_ha_en = false;
static uint16_t home_hold_s = 180;  // настраивается на /zones
static uint16_t home_pre_s = 0;     // NEW: настраивается на /zones

static bool oled_on = true;  // NEW: настраивается на /general

struct ModFlags {
  bool wb = true;
  bool ha = false;
};
static ModFlags mod_bt, mod_multi, mod_baud, mod_zonetype, mod_modzones, mod_presence, mod_factory, mod_restart,
    mod_has_t, mod_has_m, mod_has_s;

// runtime-состояние занятости
static uint32_t zone_last_seen[NZONES] = {};
static uint32_t zone_confirm_since[NZONES] = {};  // NEW: 0 = сейчас не идёт подтверждение
static char zone_pub[NZONES] = {};
static uint32_t home_last_seen = 0;
static uint32_t home_confirm_since = 0;  // NEW
static char home_pub = 0;

// Здоровье радара (публикуется наружу, см. publish_radar_health)
static char radar_online_pub = -1;  // -1 = ещё не публиковали ни разу

// Колбэки, регистрируемые из YAML (там есть доступ к id(...)):
//   module_meta_cb — (де)публикация WB-meta настроек модуля по текущим флагам;
//   info_json_cb   — JSON с инфо для /general.
static std::function<void()> module_meta_cb;
static std::function<std::string()> info_json_cb;
inline void set_module_meta_cb(std::function<void()> cb) { module_meta_cb = std::move(cb); }
inline void set_info_json_cb(std::function<std::string()> cb) { info_json_cb = std::move(cb); }
inline void call_module_meta_cb() {
  if (module_meta_cb)
    module_meta_cb();
}

inline std::string zk(size_t i, const char *suffix) {
  char buf[16];
  snprintf(buf, sizeof(buf), "z%u%s", (unsigned) i, suffix);
  return buf;
}

inline std::string encode_points(const std::vector<Pt> &pts) {
  std::string s;
  char buf[24];
  for (size_t i = 0; i < pts.size(); i++) {
    if (i)
      s += ";";
    snprintf(buf, sizeof(buf), "%d,%d", pts[i].x, pts[i].y);
    s += buf;
  }
  return s;
}

inline std::vector<Pt> decode_points(const std::string &s) {
  std::vector<Pt> pts;
  size_t pos = 0;
  while (pos < s.size() && pts.size() < MAX_POINTS) {
    size_t semi = s.find(';', pos);
    std::string tok = s.substr(pos, semi == std::string::npos ? std::string::npos : semi - pos);
    size_t comma = tok.find(',');
    if (comma != std::string::npos) {
      Pt p;
      p.x = (int16_t) atoi(tok.substr(0, comma).c_str());
      p.y = (int16_t) atoi(tok.substr(comma + 1).c_str());
      pts.push_back(p);
    }
    if (semi == std::string::npos)
      break;
    pos = semi + 1;
  }
  return pts;
}

inline void load_all() {
  for (size_t i = 0; i < NZONES; i++) {
    zones[i].name = nvs_get(zk(i, "nm").c_str(), "");
    zones[i].pts = decode_points(nvs_get(zk(i, "pt").c_str(), ""));
    zones[i].hold_s = (uint16_t) nvs_get_int_(zk(i, "ho").c_str(), 10);
    zones[i].pre_s = (uint16_t) nvs_get_int_(zk(i, "pr").c_str(), 0);
    zones[i].wb_en = nvs_get_bool_(zk(i, "wb").c_str(), true);
    zones[i].ha_en = nvs_get_bool_(zk(i, "ha").c_str(), false);
    zones[i].excl = nvs_get_bool_(zk(i, "ex").c_str(), false);
  }
  home_wb_en = nvs_get_bool_("home_wb", true);
  home_ha_en = nvs_get_bool_("home_ha", false);
  home_hold_s = (uint16_t) nvs_get_int_("home_hold", 180);
  home_pre_s = (uint16_t) nvs_get_int_("home_pre", 0);

  oled_on = nvs_get_bool_("oled_on", true);

  mod_bt.wb = nvs_get_bool_("m_bt_wb", true);
  mod_bt.ha = nvs_get_bool_("m_bt_ha", false);
  mod_multi.wb = nvs_get_bool_("m_ml_wb", true);
  mod_multi.ha = nvs_get_bool_("m_ml_ha", false);
  mod_baud.wb = nvs_get_bool_("m_bd_wb", false);
  mod_baud.ha = nvs_get_bool_("m_bd_ha", false);
  mod_zonetype.wb = nvs_get_bool_("m_zt_wb", false);
  mod_zonetype.ha = nvs_get_bool_("m_zt_ha", false);
  mod_modzones.wb = nvs_get_bool_("m_mz_wb", false);
  mod_modzones.ha = nvs_get_bool_("m_mz_ha", false);
  mod_presence.wb = nvs_get_bool_("m_pt_wb", false);
  mod_presence.ha = nvs_get_bool_("m_pt_ha", false);
  mod_factory.wb = nvs_get_bool_("m_fr_wb", false);
  mod_factory.ha = nvs_get_bool_("m_fr_ha", false);
  mod_restart.wb = nvs_get_bool_("m_rs_wb", false);
  mod_restart.ha = nvs_get_bool_("m_rs_ha", false);
  mod_has_t.wb = nvs_get_bool_("m_ht_wb", true);
  mod_has_t.ha = nvs_get_bool_("m_ht_ha", false);
  mod_has_m.wb = nvs_get_bool_("m_hm_wb", true);
  mod_has_m.ha = nvs_get_bool_("m_hm_ha", false);
  mod_has_s.wb = nvs_get_bool_("m_hs_wb", true);
  mod_has_s.ha = nvs_get_bool_("m_hs_ha", false);
}

// Уровень логирования: применяем на лету + помним в NVS (по умолчанию INFO=3).
inline void apply_log_level() {
  int lvl = nvs_get_int_("loglvl", 3);
  if (lvl < 0)
    lvl = 0;
  if (lvl > 7)
    lvl = 7;
  if (esphome::logger::global_logger != nullptr)
    esphome::logger::global_logger->set_log_level((uint8_t) lvl);
}

inline void save_zone(size_t i, const std::string &name, const std::vector<Pt> &pts, uint16_t hold_s, uint16_t pre_s,
                      bool wb_en, bool excl) {
  nvs_put(zk(i, "nm").c_str(), name);
  nvs_put(zk(i, "pt").c_str(), encode_points(pts));
  nvs_put_int_(zk(i, "ho").c_str(), hold_s);
  nvs_put_int_(zk(i, "pr").c_str(), pre_s);
  nvs_put_bool_(zk(i, "wb").c_str(), wb_en);
  nvs_put_bool_(zk(i, "ex").c_str(), excl);
}

// ------------------------------- Геометрия -----------------------------------
inline bool point_in_polygon(const std::vector<Pt> &pts, int16_t x, int16_t y) {
  if (pts.size() < 3)
    return false;
  bool inside = false;
  for (size_t i = 0, j = pts.size() - 1; i < pts.size(); j = i++) {
    int16_t xi = pts[i].x, yi = pts[i].y;
    int16_t xj = pts[j].x, yj = pts[j].y;
    bool intersect = ((yi > y) != (yj > y)) && (x < (float) (xj - xi) * (y - yi) / (float) (yj - yi) + xi);
    if (intersect)
      inside = !inside;
  }
  return inside;
}

// ------------------------------- MQTT ----------------------------------------
inline void publish_bool_(esphome::mqtt::MQTTClientComponent *mq, const char *dev, const char *ctl, bool v) {
  char topic[96];
  snprintf(topic, sizeof(topic), "/devices/%s/controls/%s", dev, ctl);
  mq->publish(topic, v ? "1" : "0", 1, 0, true);
}

inline void publish_value_(esphome::mqtt::MQTTClientComponent *mq, const char *dev, const char *ctl, long v) {
  char topic[96], buf[16];
  snprintf(topic, sizeof(topic), "/devices/%s/controls/%s", dev, ctl);
  snprintf(buf, sizeof(buf), "%ld", v);
  mq->publish(topic, buf, strlen(buf), 0, true);
}

inline void publish_empty_(esphome::mqtt::MQTTClientComponent *mq, const char *dev, const char *ctl) {
  char topic[112];
  snprintf(topic, sizeof(topic), "/devices/%s/controls/%s", dev, ctl);
  mq->publish(topic, "", 0, 0, true);
  snprintf(topic, sizeof(topic), "/devices/%s/controls/%s/meta", dev, ctl);
  mq->publish(topic, "", 0, 0, true);
}

inline bool valid_target(float x, float y) {
  if (std::isnan(x) || std::isnan(y))
    return false;
  if (x == 0 && y == 0)
    return false;
  return true;
}

// NEW: зоны исключения — гасят tv[j] для любой цели, попавшей в полигон
// зоны с excl=true. Вызывать СРАЗУ после расчёта tv[] (до set_live_targets,
// если хотите видеть игнорируемую точку на холсте для отладки — тогда сюда
// передавайте копию массива; если хотите не видеть её вовсе — вызывайте до
// set_live_targets). Единожды отфильтрованный tv[] дальше используют И
// process() (зоны/дом), И код публикации targets/target1..3 в yaml — цель
// внутри исключающей зоны нигде не всплывёт.
inline void apply_exclusion(const int16_t tx[3], const int16_t ty[3], bool tv[3]) {
  for (size_t i = 0; i < NZONES; i++) {
    if (!zones[i].active() || !zones[i].excl)
      continue;
    for (int j = 0; j < 3; j++) {
      if (tv[j] && point_in_polygon(zones[i].pts, tx[j], ty[j]))
        tv[j] = false;
    }
  }
}

// Общая функция для стейт-машины "pre_s подтверждение + hold_s удержание".
// last_seen/confirm_since — состояние конкретной зоны или "дома" (по ссылке).
// occ — сырое обнаружение в эту секунду. pre_s/hold_s — пороги в секундах.
// pub_prev — текущее опубликованное состояние ('1'/'0'/0-начальное).
// Возвращает новое состояние ('1' или '0').
inline char debounce_step(bool occ, uint32_t now, uint32_t &last_seen, uint32_t &confirm_since, char pub_prev,
                          uint16_t pre_s, uint16_t hold_s) {
  if (occ)
    last_seen = now;
  const bool holding = (last_seen != 0 && (now - last_seen) < (uint32_t) hold_s * 1000UL);

  if (pub_prev == '1') {
    // Уже "занято": остаёмся, пока держит либо сырое обнаружение, либо hold.
    // Повторное pre_s-подтверждение не требуется — это не мигающий дребезг,
    // а продолжение уже подтверждённого присутствия.
    if (occ || holding)
      return '1';
    confirm_since = 0;
    return '0';
  }

  // Сейчас "пусто": для перехода в "занято" нужно occ непрерывно >= pre_s.
  if (!occ) {
    confirm_since = 0;
    return '0';
  }
  if (confirm_since == 0)
    confirm_since = now;
  const bool confirmed = (now - confirm_since) >= (uint32_t) pre_s * 1000UL;
  return confirmed ? '1' : '0';
}

// Главный цикл: 10 Гц из on_data + страховочно 1 Гц из interval.
inline void process(esphome::mqtt::MQTTClientComponent *mq, const char *dev, const int16_t tx[3],
                    const int16_t ty[3], const bool tv[3]) {
  const uint32_t now = millis();

  const bool any = tv[0] || tv[1] || tv[2];
  const char home_now = debounce_step(any, now, home_last_seen, home_confirm_since, home_pub, home_pre_s, home_hold_s);
  if (home_wb_en && home_now != home_pub) {
    publish_bool_(mq, dev, "home", home_now == '1');
  }
  home_pub = home_now;

  for (size_t i = 0; i < NZONES; i++) {
    if (!zones[i].active() || zones[i].excl)
      continue;
    bool occ = false;
    for (int j = 0; j < 3; j++) {
      if (tv[j] && point_in_polygon(zones[i].pts, tx[j], ty[j])) {
        occ = true;
        break;
      }
    }
    const char st = debounce_step(occ, now, zone_last_seen[i], zone_confirm_since[i], zone_pub[i], zones[i].pre_s,
                                  zones[i].hold_s);
    if (zones[i].wb_en && st != zone_pub[i]) {
      char ctl[8];
      snprintf(ctl, sizeof(ctl), "zone%u", (unsigned) i);
      publish_bool_(mq, dev, ctl, st == '1');
    }
    zone_pub[i] = st;
  }
}

// NEW: здоровье радара — вызывать раз в секунду с текущим "жив ли UART".
// online = (millis() - last_data_ms) < порога (см. yaml, uart_rx_active).
inline void publish_radar_health(esphome::mqtt::MQTTClientComponent *mq, const char *dev, bool online,
                                 uint32_t age_ms) {
  const char now_pub = online ? '1' : '0';
  if (now_pub != radar_online_pub) {
    publish_bool_(mq, dev, "radar_online", online);
    radar_online_pub = now_pub;
  }
  // age публикуем всегда по изменении секунды снаружи (дедуп на стороне интервала),
  // здесь просто пишем текущее значение — вызывающий код сам решает как часто.
  publish_value_(mq, dev, "radar_age_s", (long) (age_ms / 1000));
}

inline void publish_meta(esphome::mqtt::MQTTClientComponent *mq, const char *dev) {
  char topic[112], payload[256], ctl[8];
  for (size_t i = 0; i < NZONES; i++) {
    snprintf(ctl, sizeof(ctl), "zone%u", (unsigned) i);
    if (zones[i].active() && zones[i].wb_en && !zones[i].excl) {
      std::string title = zones[i].name.empty() ? (std::string("Зона ") + std::to_string(i + 1)) : zones[i].name;
      snprintf(topic, sizeof(topic), "/devices/%s/controls/%s/meta", dev, ctl);
      snprintf(payload, sizeof(payload),
               "{\"type\":\"switch\",\"readonly\":true,\"order\":%u,\"title\":{\"ru\":\"%s\"}}",
               unsigned(20 + i), title.c_str());
      mq->publish(topic, payload, strlen(payload), 0, true);
      publish_bool_(mq, dev, ctl, zone_pub[i] == '1');
    } else {
      publish_empty_(mq, dev, ctl);
    }
  }
  if (home_wb_en) {
    snprintf(topic, sizeof(topic), "/devices/%s/controls/home/meta", dev);
    snprintf(payload, sizeof(payload),
             "{\"type\":\"switch\",\"readonly\":true,\"order\":10,\"title\":{\"ru\":\"Кто-то дома\"}}");
    mq->publish(topic, payload, strlen(payload), 0, true);
    publish_bool_(mq, dev, "home", home_pub == '1');
  } else {
    publish_empty_(mq, dev, "home");
  }
  // Диагностика радара — meta один раз тут, значения шлёт publish_radar_health.
  snprintf(topic, sizeof(topic), "/devices/%s/controls/radar_online/meta", dev);
  snprintf(payload, sizeof(payload),
           "{\"type\":\"switch\",\"readonly\":true,\"order\":41,\"title\":{\"ru\":\"Радар на связи\"}}");
  mq->publish(topic, payload, strlen(payload), 0, true);
  snprintf(topic, sizeof(topic), "/devices/%s/controls/radar_age_s/meta", dev);
  snprintf(payload, sizeof(payload),
           "{\"type\":\"value\",\"readonly\":true,\"units\":\"s\",\"order\":42,"
           "\"title\":{\"ru\":\"Радар: посл. кадр, с назад\"}}");
  mq->publish(topic, payload, strlen(payload), 0, true);
}

inline void publish_module_meta(esphome::mqtt::MQTTClientComponent *mq, const char *dev, bool bt_state,
                                bool multi_state, const std::string &baud_val, const std::string &zonetype_val,
                                float presence_val, bool has_t, bool has_m, bool has_s,
                                const std::string &native_zones_csv) {
  char topic[112], payload[256];

  auto pub_switch = [&](const ModFlags &f, const char *ctl, const char *title, bool ro, bool state) {
    if (f.wb) {
      snprintf(topic, sizeof(topic), "/devices/%s/controls/%s/meta", dev, ctl);
      snprintf(payload, sizeof(payload), "{\"type\":\"switch\",\"readonly\":%s,\"title\":{\"ru\":\"%s\"}}",
               ro ? "true" : "false", title);
      mq->publish(topic, payload, strlen(payload), 0, true);
      publish_bool_(mq, dev, ctl, state);
    } else {
      publish_empty_(mq, dev, ctl);
    }
  };

  pub_switch(mod_bt, "bluetooth", "Bluetooth модуля", false, bt_state);
  pub_switch(mod_multi, "multi_target", "Режим неск. целей", false, multi_state);
  pub_switch(mod_has_t, "mod_has_target", "Есть цель (модуль)", true, has_t);
  pub_switch(mod_has_m, "mod_has_moving", "Есть движение (модуль)", true, has_m);
  pub_switch(mod_has_s, "mod_has_still", "Есть неподвижная цель (модуль)", true, has_s);

  if (mod_baud.wb) {
    snprintf(topic, sizeof(topic), "/devices/%s/controls/mod_baud/meta", dev);
    snprintf(payload, sizeof(payload),
             "{\"type\":\"text\",\"readonly\":false,\"title\":{\"ru\":\"⚠ Скорость UART модуля\"}}");
    mq->publish(topic, payload, strlen(payload), 0, true);
    snprintf(topic, sizeof(topic), "/devices/%s/controls/mod_baud", dev);
    mq->publish(topic, baud_val.c_str(), baud_val.size(), 0, true);
  } else {
    publish_empty_(mq, dev, "mod_baud");
  }

  if (mod_zonetype.wb) {
    snprintf(topic, sizeof(topic), "/devices/%s/controls/mod_zonetype/meta", dev);
    snprintf(payload, sizeof(payload),
             "{\"type\":\"text\",\"readonly\":false,\"title\":{\"ru\":\"Режим родных зон модуля\"}}");
    mq->publish(topic, payload, strlen(payload), 0, true);
    snprintf(topic, sizeof(topic), "/devices/%s/controls/mod_zonetype", dev);
    mq->publish(topic, zonetype_val.c_str(), zonetype_val.size(), 0, true);
  } else {
    publish_empty_(mq, dev, "mod_zonetype");
  }

  if (mod_presence.wb) {
    snprintf(topic, sizeof(topic), "/devices/%s/controls/mod_presence_timeout/meta", dev);
    snprintf(payload, sizeof(payload),
             "{\"type\":\"range\",\"readonly\":false,\"min\":0,\"max\":3600,\"title\":{\"ru\":\"Presence timeout модуля, с\"}}");
    mq->publish(topic, payload, strlen(payload), 0, true);
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", (int) presence_val);
    snprintf(topic, sizeof(topic), "/devices/%s/controls/mod_presence_timeout", dev);
    mq->publish(topic, buf, strlen(buf), 0, true);
  } else {
    publish_empty_(mq, dev, "mod_presence_timeout");
  }

  if (mod_factory.wb) {
    snprintf(topic, sizeof(topic), "/devices/%s/controls/mod_factory_reset/meta", dev);
    snprintf(payload, sizeof(payload),
             "{\"type\":\"pushbutton\",\"readonly\":false,\"title\":{\"ru\":\"Factory reset модуля\"}}");
    mq->publish(topic, payload, strlen(payload), 0, true);
  } else {
    publish_empty_(mq, dev, "mod_factory_reset");
  }
  if (mod_restart.wb) {
    snprintf(topic, sizeof(topic), "/devices/%s/controls/mod_restart/meta", dev);
    snprintf(payload, sizeof(payload),
             "{\"type\":\"pushbutton\",\"readonly\":false,\"title\":{\"ru\":\"Restart модуля\"}}");
    mq->publish(topic, payload, strlen(payload), 0, true);
  } else {
    publish_empty_(mq, dev, "mod_restart");
  }

  if (mod_modzones.wb) {
    snprintf(topic, sizeof(topic), "/devices/%s/controls/mod_native_zones/meta", dev);
    snprintf(payload, sizeof(payload),
             "{\"type\":\"text\",\"readonly\":false,\"title\":{\"ru\":\"Родные зоны модуля (x1,y1,x2,y2;...)\"}}");
    mq->publish(topic, payload, strlen(payload), 0, true);
    snprintf(topic, sizeof(topic), "/devices/%s/controls/mod_native_zones", dev);
    mq->publish(topic, native_zones_csv.c_str(), native_zones_csv.size(), 0, true);
  } else {
    publish_empty_(mq, dev, "mod_native_zones");
  }
}

// ------------------------------- Веб-хелперы ----------------------------------
inline std::string esc(const std::string &s) {  // HTML-контекст
  std::string o;
  o.reserve(s.size());
  for (char c : s) {
    switch (c) {
      case '&': o += "&amp;"; break;
      case '"': o += "&quot;"; break;
      case '<': o += "&lt;"; break;
      case '>': o += "&gt;"; break;
      default: o += c;
    }
  }
  return o;
}

inline std::string js_esc(const std::string &s) {  // строковый литерал внутри <script>
  std::string o;
  o.reserve(s.size());
  for (char c : s) {
    switch (c) {
      case '\\': o += "\\\\"; break;
      case '"': o += "\\\""; break;
      case '<': o += "\\u003C"; break;  // защита от </script>
      case '\n': o += "\\n"; break;
      case '\r': break;
      default: o += c;
    }
  }
  return o;
}

inline std::string nav_html(const char *active) {
  auto item = [&](const char *href, const char *label, const char *key) {
    std::string s = "<a href='";
    s += href;
    s += "'";
    s += " class='navbtn";
    if (strcmp(active, key) == 0)
      s += " act";
    s += "'><span>";
    s += label;
    s += "</span></a>";
    return s;
  };
  // Порядок вкладок по явному запросу: ESPHome (штатная страница ESPHome —
  // ручное управление/OTA) первой, затем Зоны, Интеграции, Система.
  // Вкладка "Статус" убрана целиком (была признана лишней).
  return "<nav>" + item("/", "ESPHome", "esphome") + item("/zones", "Зоны", "zones") +
         item("/ha", "Интеграции", "ha") + item("/general", "Система", "general") + "</nav>";
}

// Стиль по референсу пользователя ("Navy Mirage" — тёмно-синий градиент,
// закруглённые "таблетки" на всю ширину). Логика canvas/JS зон не менялась,
// только разметка/CSS вокруг неё.
static const char *const PAGE_CSS =
    ":root{--navy-dark:#182a4a;--navy-mid:#2c4570;--navy-light:#4470a8;--bg:#1c2b48;"
    "--surface:#25395e;--surface-2:#304a75;--ink:#eef2f9;--muted:#a9b7cc;--border:rgba(255,255,255,.10);"
    "--accent-1:#2f5fa8;--accent-2:#5b9dff}"
    "*{box-sizing:border-box}"
    "body{font-family:'Segoe UI',system-ui,-apple-system,sans-serif;max-width:860px;margin:22px auto;"
    "padding:0 18px 40px;font-size:15px;line-height:1.55;color:var(--ink);"
    "background:linear-gradient(160deg,#1c2b48,#2c4570 55%,#1c2b48)}"
    // Навигация — растянута на всю ширину, равные по ширине "таблетки".
    // Акцентный градиент (--accent-1/--accent-2) — ярче, чем фон, чтобы
    // кнопки не сливались со страницей (была жалоба "кнопки слишком тёмные").
    "nav{display:flex;gap:10px;margin-bottom:22px}"
    "nav a.navbtn{flex:1;text-decoration:none;color:#fff;font-weight:600;font-size:13px;"
    "letter-spacing:.06em;text-transform:uppercase;text-align:center;padding:15px 10px;border-radius:999px;"
    "background:linear-gradient(135deg,var(--accent-1),var(--accent-2));"
    "box-shadow:0 4px 14px rgba(10,20,40,.4);transition:transform .12s ease,box-shadow .12s ease;"
    "border:1px solid rgba(255,255,255,.18)}"
    "nav a.navbtn span{display:block}"
    "nav a.navbtn:hover{transform:translateY(-1px);box-shadow:0 6px 18px rgba(10,20,40,.5)}"
    "nav a.navbtn.act{background:linear-gradient(135deg,var(--accent-2),var(--accent-1));"
    "box-shadow:inset 0 0 0 2px rgba(255,255,255,.45),0 4px 14px rgba(10,20,40,.4)}"
    "h3{margin:6px 0 16px;font-size:19px;font-weight:700;color:#fff;letter-spacing:.01em}"
    "fieldset{margin:0 0 18px;border:1px solid var(--border);border-radius:14px;padding:18px 20px;"
    "background:var(--surface);box-shadow:0 2px 10px rgba(0,0,0,.18)}"
    "legend{padding:0 8px;font-weight:700;color:#cfe0fb;font-size:14px}"
    "table{border-collapse:collapse;width:100%;border-radius:10px;overflow:hidden}"
    "td,th{border:1px solid var(--border);padding:8px 10px;text-align:center}"
    "th{background:var(--surface-2);color:#cfe0fb;font-weight:600}"
    // Кнопки действий — тот же яркий градиент, что и навигация, просто не
    // растянуты на всю ширину. Вторичные (Отменить/Очистить и т.п.) —
    // приглушённые, чтобы не спорить взглядом с основным действием "Сохранить".
    "button,a.btn{display:inline-block;text-decoration:none;padding:11px 22px;font-size:14px;cursor:pointer;"
    "border:1px solid rgba(255,255,255,.18);border-radius:999px;"
    "background:linear-gradient(135deg,var(--accent-1),var(--accent-2));color:#fff;font-weight:600;"
    "letter-spacing:.02em;box-shadow:0 3px 10px rgba(10,20,40,.35);transition:transform .12s ease;white-space:nowrap}"
    "button:hover,a.btn:hover{transform:translateY(-1px);box-shadow:0 5px 14px rgba(10,20,40,.45)}"
    "button.btn-secondary{background:transparent;color:var(--muted);border:1px solid var(--border);"
    "box-shadow:none;font-weight:500}"
    "button.btn-secondary:hover{color:var(--ink);border-color:var(--accent-2);transform:none}"
    "label{display:inline-block;margin:6px 10px 6px 0;font-size:13.5px;color:var(--muted)}"
    "input[type=text],input[type=number]{font-size:14px;padding:8px 10px;border:1px solid var(--border);"
    "border-radius:8px;background:var(--surface-2);color:var(--ink);transition:border-color .12s ease}"
    "input[type=text]:focus,input[type=number]:focus{outline:none;border-color:var(--accent-2)}"
    "select{font-size:14px;padding:8px 10px;border:1px solid var(--border);border-radius:8px;"
    "background:var(--surface-2);color:var(--ink)}"
    "textarea{background:var(--surface-2);color:var(--ink);border:1px solid var(--border);border-radius:8px;"
    "width:100%;padding:10px}"
    "a{color:#a9c8f5}"
    ".hint{color:var(--muted);font-size:12.5px;line-height:1.6}.ok{color:#4ade80;font-weight:600}"
    ".warn{color:#fbbf24;font-weight:600}"
    ".pill{display:inline-block;padding:4px 12px;border-radius:20px;font-size:12px;font-weight:600}"
    ".pill.on{background:rgba(74,222,128,.18);color:#4ade80}.pill.off{background:rgba(255,255,255,.07);color:var(--muted)}"
    ".grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(150px,1fr));gap:10px}"
    ".card{border-radius:12px;padding:10px 12px;background:var(--surface);border:1px solid var(--border);"
    "box-shadow:0 2px 8px rgba(0,0,0,.18)}"
    ".card b{display:block;font-size:13px;color:var(--muted);margin-bottom:4px;font-weight:600}"
    // --- Единая раскладка "подпись слева (фикс. ширина) / поле справа" для
    // всех форм (Зоны/Интеграции/Система). Подпись — фиксированная колонка,
    // поле — либо тянется на всю оставшуюся ширину (текст/select), либо
    // остаётся компактным (число) — раньше все инпуты растягивались на всю
    // ширину карточки, включая маленькие числовые поля, отсюда и "поехавшая"
    // вёрстка.
    ".field{display:flex;align-items:center;gap:16px;margin-top:14px}"
    ".field>.flabel{flex:0 0 200px;width:200px;margin:0;color:var(--muted);font-size:13.5px}"
    ".field>.fctrl{flex:1 1 auto;min-width:0;display:flex;align-items:center;gap:8px}"
    ".field>.fctrl input[type=text],.field>.fctrl select{width:100%;max-width:320px}"
    ".field>.fctrl input[type=number]{width:90px;flex:0 0 auto}"
    "@media (max-width:560px){.field{flex-wrap:wrap;gap:6px}.field>.flabel{flex:0 0 100%;width:100%}}"
    // Строка действий внизу каждой карточки — статус-сообщение и основная
    // кнопка "Сохранить" справа, на одной линии, с отбивкой сверху.
    ".actions{display:flex;justify-content:flex-end;align-items:center;gap:12px;margin-top:18px;"
    "padding-top:14px;border-top:1px solid var(--border);flex-wrap:wrap}"
    // Обёртка холста — резиновая, квадратная, по центру, во всю ширину карточки.
    ".canvas-wrap{width:100%;max-width:640px;margin:0 auto}"
    ".canvas-wrap canvas{display:block;width:100%;height:auto}"
    // Вспомогательная строка под холстом (Отменить/Очистить) — выровнена по
    // левому краю под тем же отступом, что и подписи полей ниже, без тесноты.
    ".zone-tools{display:flex;gap:10px;margin-top:14px}";

inline std::string page_head(const char *title, const char *active) {
  std::string p = "<!DOCTYPE html><html lang='ru'><head><meta charset='utf-8'>"
                  "<meta name='viewport' content='width=device-width, initial-scale=1'><title>";
  p += title;
  p += "</title><style>";
  p += PAGE_CSS;
  p += "</style></head><body>";
  p += nav_html(active);
  return p;
}

// Живые цели для холста
static int16_t live_tx[3] = {0, 0, 0};
static int16_t live_ty[3] = {0, 0, 0};
static bool live_tv[3] = {false, false, false};

inline void set_live_targets(const int16_t tx[3], const int16_t ty[3], const bool tv[3]) {
  for (int i = 0; i < 3; i++) {
    live_tx[i] = tx[i];
    live_ty[i] = ty[i];
    live_tv[i] = tv[i];
  }
}

// ==============================================================================
// /zones — холст 8x8 м (720x720 px, одинаковый масштаб по осям), резиново
// растянут на всю ширину карточки через .canvas-wrap (см. PAGE_CSS) — не
// теряет квадратную пропорцию и не размывается благодаря CSS-скейлу
// поверх фиксированного логического разрешения канваса.
// ==============================================================================
inline std::string build_zones_page() {
  std::string p = page_head("Зоны LD2450", "zones");
  p += "<h3>Зоны присутствия</h3>"
       "<p class='hint'>Клик по холсту — добавить точку текущей зоны (до 8). Пунктир — реальный"
       " сектор обзора датчика (±60°, до 6 м). Тёмные точки — живые цели. Координата курсора — под холстом.</p>"
       "<div class='canvas-wrap'><canvas id='c' width='720' height='720' style='border:1px solid "
       "rgba(255,255,255,.15);border-radius:10px'></canvas></div>"
       "<div class='hint' id='cursor' style='text-align:center;margin-top:6px'>x: —, y: —</div>"
       "<fieldset><legend>Зона</legend>"
       "<div class='field' style='margin-top:0'><span class='flabel'>Редактируем зону</span>"
       "<span class='fctrl'><select id='zsel'></select></span></div>"
       "<div class='zone-tools'>"
       "<button type='button' class='btn-secondary' onclick='undoPt()'>Отменить точку</button>"
       "<button type='button' class='btn-secondary' onclick='clearPts()'>Очистить зону</button>"
       "</div>"
       "<div class='field'><span class='flabel'>Имя</span>"
       "<span class='fctrl'><input id='nm' type='text' maxlength='23'></span></div>"
       "<div class='field'><span class='flabel'></span>"
       "<span class='fctrl'><label style='margin:0'><input id='excl' type='checkbox' "
       "onchange='toggleExcl()'> Зона исключения</label></span></div>"
       "<p class='hint' id='exclhint'>Цели внутри зоны исключения полностью игнорируются — не считаются"
       " присутствием нигде (ни в «дома», ни в обычных зонах, ни в счётчике целей). Используйте для"
       " фантомной/ложной цели, которую радар видит в одной и той же точке (мебель, отражение).</p>"
       "<div id='normalFields'>"
       "<div class='field'><span class='flabel'>Подтверждение, с</span>"
       "<span class='fctrl'><input id='pr' type='number' min='0' max='60' value='0'></span></div>"
       "<div class='field'><span class='flabel'>Удержание, с</span>"
       "<span class='fctrl'><input id='ho' type='number' min='0' max='600' value='10'></span></div>"
       "<div class='field'><span class='flabel'></span>"
       "<span class='fctrl'><label style='margin:0'><input id='wb' type='checkbox' checked> "
       "в Wiren Board</label></span></div>"
       "<p class='hint'>«Подтверждение» — сколько секунд цель должна непрерывно находиться в зоне, прежде чем"
       " зона перейдёт в «занято» (фильтр ложных срабатываний/дребезга). 0 — как раньше, мгновенно.</p>"
       "</div>"
       "<div class='actions'><span id='msg'></span>"
       "<button type='button' onclick='saveZone()'>Сохранить зону</button></div>"
       "</fieldset>"
       "<fieldset><legend>«Кто-то дома»</legend>"
       "<div class='field' style='margin-top:0'><span class='flabel'></span>"
       "<span class='fctrl'><label style='margin:0'><input id='homewb' type='checkbox'" +
       std::string(home_wb_en ? " checked" : "") +
       "> Передавать в Wiren Board</label></span></div>"
       "<div class='field'><span class='flabel'>Подтверждение, с</span>"
       "<span class='fctrl'><input id='homepre' type='number' min='0' max='60' value='" +
       std::to_string(home_pre_s) +
       "'></span></div>"
       "<div class='field'><span class='flabel'>Удержание, с</span>"
       "<span class='fctrl'><input id='homehold' type='number' min='10' max='3600' value='" +
       std::to_string(home_hold_s) +
       "'></span></div>"
       "<div class='actions'><span id='hmsg'></span>"
       "<button type='button' onclick='saveHome()'>Сохранить</button></div>"
       "</fieldset>"
       "<p class='hint'>Галочки Home Assistant и функций модуля — на странице <a href='/ha'>Интеграции</a>.</p>"
       "<script>";

  p += "var Z=[";
  for (size_t i = 0; i < NZONES; i++) {
    if (i)
      p += ",";
    p += "{nm:\"" + js_esc(zones[i].name) + "\",ho:" + std::to_string(zones[i].hold_s) +
         ",pr:" + std::to_string(zones[i].pre_s) + ",wb:" + (zones[i].wb_en ? "true" : "false") +
         ",excl:" + (zones[i].excl ? "true" : "false") + ",pts:[";
    for (size_t k = 0; k < zones[i].pts.size(); k++) {
      if (k)
        p += ",";
      p += "[" + std::to_string(zones[i].pts[k].x) + "," + std::to_string(zones[i].pts[k].y) + "]";
    }
    p += "]}";
  }
  p += "];var MAXP=" + std::to_string(MAX_POINTS) + ";";

  p += R"JS(
var cv=document.getElementById('c'), ctx=cv.getContext('2d');
var CV=720, CV2=CV/2;
var sel=document.getElementById('zsel');
function selLabel(i){ return (Z[i].excl?'⛔ ':'')+'Зона '+(i+1)+(Z[i].nm?' — '+Z[i].nm:''); }
for (var i=0;i<10;i++){ var o=document.createElement('option'); o.value=i; o.text=selLabel(i); sel.appendChild(o); }
var cur=0, live={t:[]};

// Мир: X -4000..4000 мм, Y 0..8000 мм. Холст CVxCV px, одинаковый масштаб по осям.
// Логическое разрешение задаётся атрибутами width/height канваса (сейчас 720) —
// CSS (.canvas-wrap) резиново растягивает/сжимает готовую картинку, сохраняя
// квадратную пропорцию и центрируя по ширине страницы.
var S=CV/8000;
function mm2px(x,y){ return [CV2 + x*S, CV - y*S]; }
function px2mm(px,py){ return [(px-CV2)/S, (CV-py)/S]; }

function draw(){
  ctx.clearRect(0,0,CV,CV);
  ctx.fillStyle='#101a2e'; ctx.fillRect(0,0,CV,CV);
  // сетка 0.5 м (едва видная) и 1 м
  for (var m=-4000; m<=4000; m+=500){
    var a=mm2px(m,0), b=mm2px(m,8000);
    ctx.strokeStyle = (m%1000===0)?'rgba(255,255,255,.18)':'rgba(255,255,255,.06)'; ctx.lineWidth=1;
    ctx.beginPath(); ctx.moveTo(a[0]+.5,a[1]); ctx.lineTo(b[0]+.5,b[1]); ctx.stroke();
  }
  for (var m=0; m<=8000; m+=500){
    var a=mm2px(-4000,m), b=mm2px(4000,m);
    ctx.strokeStyle = (m%1000===0)?'rgba(255,255,255,.18)':'rgba(255,255,255,.06)'; ctx.lineWidth=1;
    ctx.beginPath(); ctx.moveTo(a[0],a[1]+.5); ctx.lineTo(b[0],b[1]+.5); ctx.stroke();
  }
  // подписи метража
  ctx.fillStyle='rgba(255,255,255,.45)'; ctx.font='13px sans-serif'; ctx.textAlign='center';
  for (var m=-4; m<=4; m++){ if(m!==0){ var q=mm2px(m*1000,0); ctx.fillText(m+'м', q[0], CV-6); } }
  ctx.textAlign='left';
  for (var m=1; m<=7; m++){ var q=mm2px(-4000,m*1000); ctx.fillText(m+'м', 5, q[1]-3); }

  // сектор обзора датчика: ±60°, дальность 6 м — тонким пунктиром
  var s0=mm2px(0,0);
  ctx.save();
  ctx.setLineDash([7,6]); ctx.strokeStyle='#ff6b6b'; ctx.lineWidth=1.5;
  var R=6000*S;
  ctx.beginPath(); ctx.moveTo(s0[0],s0[1]);
  ctx.lineTo(s0[0]+R*Math.sin(-Math.PI/3), s0[1]-R*Math.cos(-Math.PI/3)); ctx.stroke();
  ctx.beginPath(); ctx.moveTo(s0[0],s0[1]);
  ctx.lineTo(s0[0]+R*Math.sin(Math.PI/3), s0[1]-R*Math.cos(Math.PI/3)); ctx.stroke();
  ctx.beginPath(); ctx.arc(s0[0], s0[1], R, -Math.PI/2-Math.PI/3, -Math.PI/2+Math.PI/3); ctx.stroke();
  ctx.restore();

  // датчик
  ctx.fillStyle='#5b9dff'; ctx.beginPath(); ctx.arc(s0[0],s0[1],7,0,7); ctx.fill();

  // остальные зоны (бледно), текущая (ярко); зоны исключения — оранжевым,
  // чтобы визуально не путать с обычными зонами присутствия.
  for (var zi=0; zi<10; zi++){
    var pts=Z[zi].pts;
    if (pts.length<1) continue;
    var curz = (zi===cur);
    var isExcl = Z[zi].excl;
    var mainClr = isExcl ? '#ff9f45' : '#5b9dff';
    ctx.beginPath();
    for (var i=0;i<pts.length;i++){ var q=mm2px(pts[i][0],pts[i][1]); if(i===0) ctx.moveTo(q[0],q[1]); else ctx.lineTo(q[0],q[1]); }
    if (pts.length>=3) ctx.closePath();
    if (pts.length>=3){
      ctx.fillStyle = curz ? (isExcl?'rgba(255,159,69,.30)':'rgba(91,157,255,.30)') : 'rgba(255,255,255,.06)';
      ctx.fill();
    }
    ctx.strokeStyle = curz?mainClr:'rgba(255,255,255,.35)'; ctx.lineWidth = curz?2.5:1.5;
    if (isExcl) ctx.setLineDash([6,4]); else ctx.setLineDash([]);
    ctx.stroke();
    ctx.setLineDash([]);
    if (curz){
      ctx.fillStyle='#ff4d4d';
      for (var i=0;i<pts.length;i++){ var q=mm2px(pts[i][0],pts[i][1]); ctx.beginPath(); ctx.arc(q[0],q[1],5,0,7); ctx.fill(); }
    }
  }
  // живые цели
  ctx.fillStyle='#ffd166';
  for (var i=0;i<live.t.length;i++){ var q=mm2px(live.t[i][0],live.t[i][1]); ctx.beginPath(); ctx.arc(q[0],q[1],8,0,7); ctx.fill(); }
}

function canvasPos(ev){
  var r=cv.getBoundingClientRect();
  return [ (ev.clientX-r.left)*(CV/r.width), (ev.clientY-r.top)*(CV/r.height) ];
}
cv.addEventListener('click', function(ev){
  var p=canvasPos(ev), mm=px2mm(p[0],p[1]);
  if (mm[1]<0) mm[1]=0;
  if (Z[cur].pts.length<MAXP) Z[cur].pts.push([Math.round(mm[0]/10)*10, Math.round(mm[1]/10)*10]);
  draw();
});
cv.addEventListener('mousemove', function(ev){
  var p=canvasPos(ev), mm=px2mm(p[0],p[1]);
  document.getElementById('cursor').innerText='x: '+Math.round(mm[0])+' мм, y: '+Math.round(mm[1])+' мм';
});

function clearPts(){ Z[cur].pts=[]; draw(); }
function undoPt(){ Z[cur].pts.pop(); draw(); }
function toggleExcl(){
  var excl=document.getElementById('excl').checked;
  document.getElementById('normalFields').style.display = excl ? 'none' : '';
  document.getElementById('exclhint').style.display = excl ? '' : 'none';
}
function loadForm(){
  document.getElementById('nm').value=Z[cur].nm;
  document.getElementById('ho').value=Z[cur].ho;
  document.getElementById('pr').value=Z[cur].pr;
  document.getElementById('wb').checked=Z[cur].wb;
  document.getElementById('excl').checked=Z[cur].excl;
  toggleExcl();
  draw();
}
sel.addEventListener('change', function(){ cur=parseInt(sel.value); loadForm(); });
loadForm();

function saveZone(){
  Z[cur].nm=document.getElementById('nm').value;
  Z[cur].ho=parseInt(document.getElementById('ho').value)||10;
  Z[cur].pr=parseInt(document.getElementById('pr').value)||0;
  Z[cur].wb=document.getElementById('wb').checked;
  Z[cur].excl=document.getElementById('excl').checked;
  var body='what=zone&zone='+cur+'&nm='+encodeURIComponent(Z[cur].nm)+'&ho='+Z[cur].ho+'&pr='+Z[cur].pr+
           '&wb='+(Z[cur].wb?'1':'0')+'&excl='+(Z[cur].excl?'1':'0')+
           '&pts='+encodeURIComponent(Z[cur].pts.map(function(q){return q[0]+','+q[1];}).join(';'));
  fetch('/zones/save',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:body})
    .then(function(r){ if(!r.ok) throw 0; return r.text(); })
    .then(function(){ sel.options[cur].text=selLabel(cur);
      var m=document.getElementById('msg'); m.className='ok'; m.innerText='Сохранено и применено';
      setTimeout(function(){m.innerText='';},3000); })
    .catch(function(){ var m=document.getElementById('msg'); m.className='warn'; m.innerText='Ошибка сохранения'; });
}
function saveHome(){
  var body='what=home&homewb='+(document.getElementById('homewb').checked?'1':'0')+
           '&homepre='+(parseInt(document.getElementById('homepre').value)||0)+
           '&homehold='+(parseInt(document.getElementById('homehold').value)||180);
  fetch('/zones/save',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:body})
    .then(function(r){ if(!r.ok) throw 0; return r.text(); })
    .then(function(){ var m=document.getElementById('hmsg'); m.className='ok'; m.innerText='Сохранено';
      setTimeout(function(){m.innerText='';},3000); })
    .catch(function(){ var m=document.getElementById('hmsg'); m.className='warn'; m.innerText='Ошибка'; });
}
function poll(){ fetch('/zones/live').then(function(r){return r.json();}).then(function(j){ live=j; draw(); }).catch(function(){}); }
setInterval(poll,1000); poll();
</script></body></html>)JS";
  return p;
}

inline std::string get_param_or(esphome::web_server_idf::AsyncWebServerRequest *req, const char *name,
                                const char *def) {
  auto *p = req->getParam(name);
  return p ? p->value() : std::string(def);
}

class ZonesFormHandler : public esphome::web_server_idf::AsyncWebHandler {
 public:
  bool canHandle(esphome::web_server_idf::AsyncWebServerRequest *request) const override {
    char buf[esphome::web_server_idf::AsyncWebServerRequest::URL_BUF_SIZE];
    return request->method() == HTTP_GET && request->url_to(buf) == "/zones";
  }
  void handleRequest(esphome::web_server_idf::AsyncWebServerRequest *request) override {
    request->send(200, "text/html; charset=utf-8", build_zones_page().c_str());
  }
};

class ZonesLiveHandler : public esphome::web_server_idf::AsyncWebHandler {
 public:
  bool canHandle(esphome::web_server_idf::AsyncWebServerRequest *request) const override {
    char buf[esphome::web_server_idf::AsyncWebServerRequest::URL_BUF_SIZE];
    return request->method() == HTTP_GET && request->url_to(buf) == "/zones/live";
  }
  void handleRequest(esphome::web_server_idf::AsyncWebServerRequest *request) override {
    std::string j = "{\"t\":[";
    bool first = true;
    for (int i = 0; i < 3; i++) {
      if (!live_tv[i])
        continue;
      if (!first)
        j += ",";
      j += "[" + std::to_string(live_tx[i]) + "," + std::to_string(live_ty[i]) + "]";
      first = false;
    }
    j += "]}";
    request->send(200, "application/json", j.c_str());
  }
};

class ZonesSaveHandler : public esphome::web_server_idf::AsyncWebHandler {
 public:
  ZonesSaveHandler(esphome::mqtt::MQTTClientComponent *mq, const char *dev) : mq_(mq), dev_(dev) {}
  bool canHandle(esphome::web_server_idf::AsyncWebServerRequest *request) const override {
    char buf[esphome::web_server_idf::AsyncWebServerRequest::URL_BUF_SIZE];
    return request->method() == HTTP_POST && request->url_to(buf) == "/zones/save";
  }
  void handleRequest(esphome::web_server_idf::AsyncWebServerRequest *request) override {
    std::string what = get_param_or(request, "what", "zone");
    if (what == "home") {
      nvs_put_bool_("home_wb", get_param_or(request, "homewb", "1") == "1");
      int hh = atoi(get_param_or(request, "homehold", "180").c_str());
      if (hh < 10)
        hh = 10;
      if (hh > 3600)
        hh = 3600;
      nvs_put_int_("home_hold", hh);
      int hp = atoi(get_param_or(request, "homepre", "0").c_str());
      if (hp < 0)
        hp = 0;
      if (hp > 60)
        hp = 60;
      nvs_put_int_("home_pre", hp);
    } else {
      size_t i = (size_t) atoi(get_param_or(request, "zone", "0").c_str());
      if (i >= NZONES) {
        request->send(400, "text/plain", "bad zone index");
        return;
      }
      std::string nm = get_param_or(request, "nm", "");
      int ho = atoi(get_param_or(request, "ho", "10").c_str());
      if (ho < 0)
        ho = 0;
      if (ho > 600)
        ho = 600;
      int pr = atoi(get_param_or(request, "pr", "0").c_str());
      if (pr < 0)
        pr = 0;
      if (pr > 60)
        pr = 60;
      bool wb_en = get_param_or(request, "wb", "0") == "1";
      bool excl = get_param_or(request, "excl", "0") == "1";
      std::vector<Pt> pts = decode_points(get_param_or(request, "pts", ""));
      save_zone(i, nm, pts, (uint16_t) ho, (uint16_t) pr, wb_en, excl);
    }
    load_all();
    publish_meta(mq_, dev_);
    request->send(200, "text/plain; charset=utf-8", "OK");
  }

 protected:
  esphome::mqtt::MQTTClientComponent *mq_;
  const char *dev_;
};

inline void init_web(esphome::web_server_base::WebServerBase *base, esphome::mqtt::MQTTClientComponent *mq,
                     const char *dev) {
  static ZonesFormHandler form_handler;
  static ZonesLiveHandler live_handler;
  static ZonesSaveHandler save_handler(mq, dev);
  base->add_handler_without_auth(&form_handler);
  base->add_handler_without_auth(&live_handler);
  base->add_handler_without_auth(&save_handler);
}

// ==============================================================================
// /ha — "Интеграции": таблица функция | WB | HA.
// WB применяется сразу; смена HA-галочек => перезагрузка с автовозвратом.
// ==============================================================================
struct ModRow {
  const char *key;  // короткий ключ для имени полей формы: bt, ml, bd, zt, mz, pt, fr, rs, ht, hm, hs
  const char *label;
  ModFlags *flags;
};

inline std::vector<ModRow> module_rows() {
  return {
      {"bt", "Bluetooth модуля", &mod_bt},
      {"ml", "Режим неск. целей (single/multi)", &mod_multi},
      {"bd", "⚠ Скорость UART модуля", &mod_baud},
      {"zt", "Режим родных зон модуля", &mod_zonetype},
      {"mz", "Координаты родных 3 зон модуля", &mod_modzones},
      {"pt", "Presence timeout модуля", &mod_presence},
      {"fr", "Кнопка Factory reset модуля", &mod_factory},
      {"rs", "Кнопка Restart модуля", &mod_restart},
      {"ht", "Есть цель (has_target)", &mod_has_t},
      {"hm", "Есть движение (has_moving)", &mod_has_m},
      {"hs", "Есть неподвижная (has_still)", &mod_has_s},
  };
}

inline std::string build_ha_page() {
  std::string p = page_head("Интеграции", "ha");
  p += "<h3>Интеграции: Wiren Board и Home Assistant</h3>"
       "<p class='hint'>WB-галочки применяются сразу. Если менялись HA-галочки — устройство"
       " перезагрузится (ESPHome применяет видимость сущностей только на старте), страница вернётся сама.</p>"
       "<form method='POST' action='/ha/save'>"
       "<fieldset><legend>Функции модуля LD2450</legend><table>"
       "<tr><th>Функция</th><th>WB</th><th>HA</th></tr>";
  for (auto &row : module_rows()) {
    p += "<tr><td style='text-align:left'>" + std::string(row.label) + "</td><td><input type='checkbox' name='w_" +
         row.key + "' value='1'" + (row.flags->wb ? " checked" : "") + "></td><td><input type='checkbox' name='h_" +
         row.key + "' value='1'" + (row.flags->ha ? " checked" : "") + "></td></tr>";
  }
  p += "</table></fieldset>"
       "<fieldset><legend>Зоны и присутствие — видимость в HA</legend>"
       "<p class='hint'>Их WB-галочки — на странице <a href='/zones'>Зоны</a>.</p>"
       "<div class='grid'>";
  for (size_t i = 0; i < NZONES; i++) {
    if (zones[i].excl)
      continue;  // зоны исключения ничего не публикуют — нечего показывать в HA
    std::string label =
        "Зона " + std::to_string(i + 1) + (zones[i].name.empty() ? "" : (" (" + esc(zones[i].name) + ")"));
    char nm[10];
    snprintf(nm, sizeof(nm), "zha%u", (unsigned) i);
    p += "<label style='margin:0'><input type='checkbox' name='" + std::string(nm) + "' value='1'" +
         (zones[i].ha_en ? " checked" : "") + "> " + label + "</label>";
  }
  p += "<label style='margin:0'><input type='checkbox' name='home_ha' value='1'" +
       std::string(home_ha_en ? " checked" : "") + "> Кто-то дома</label>";
  p += "</div>"
       "</fieldset><div class='actions'><button type='submit'>Сохранить</button></div></form></body></html>";
  return p;
}

class HaFormHandler : public esphome::web_server_idf::AsyncWebHandler {
 public:
  bool canHandle(esphome::web_server_idf::AsyncWebServerRequest *request) const override {
    char buf[esphome::web_server_idf::AsyncWebServerRequest::URL_BUF_SIZE];
    return request->method() == HTTP_GET && request->url_to(buf) == "/ha";
  }
  void handleRequest(esphome::web_server_idf::AsyncWebServerRequest *request) override {
    request->send(200, "text/html; charset=utf-8", build_ha_page().c_str());
  }
};

class HaSaveHandler : public esphome::web_server_idf::AsyncWebHandler {
 public:
  bool canHandle(esphome::web_server_idf::AsyncWebServerRequest *request) const override {
    char buf[esphome::web_server_idf::AsyncWebServerRequest::URL_BUF_SIZE];
    return request->method() == HTTP_POST && request->url_to(buf) == "/ha/save";
  }
  void handleRequest(esphome::web_server_idf::AsyncWebServerRequest *request) override {
    bool ha_changed = false;
    char key[12];

    for (auto &row : module_rows()) {
      snprintf(key, sizeof(key), "w_%s", row.key);
      bool w = request->hasParam(key);
      snprintf(key, sizeof(key), "h_%s", row.key);
      bool h = request->hasParam(key);
      if (h != row.flags->ha)
        ha_changed = true;
      char nk[12];
      snprintf(nk, sizeof(nk), "m_%s_wb", row.key);
      nvs_put_bool_(nk, w);
      snprintf(nk, sizeof(nk), "m_%s_ha", row.key);
      nvs_put_bool_(nk, h);
    }
    for (size_t i = 0; i < NZONES; i++) {
      snprintf(key, sizeof(key), "zha%u", (unsigned) i);
      bool h = request->hasParam(key);
      if (h != zones[i].ha_en)
        ha_changed = true;
      nvs_put_bool_(zk(i, "ha").c_str(), h);
    }
    {
      bool h = request->hasParam("home_ha");
      if (h != home_ha_en)
        ha_changed = true;
      nvs_put_bool_("home_ha", h);
    }

    load_all();
    call_module_meta_cb();  // WB-часть применяется сразу

    if (ha_changed) {
      // Автовозврат: страница сама перезагрузится на /ha, когда ESP поднимется.
      request->send(200, "text/html; charset=utf-8",
                    "<html><head><meta charset='utf-8'><meta http-equiv='refresh' content='14;url=/ha'></head>"
                    "<body style='font-family:sans-serif'><h3>Сохранено. Перезагрузка для применения "
                    "видимости в Home Assistant...</h3><p>Страница вернётся автоматически через ~15 секунд.</p>"
                    "</body></html>");
      delay(1200);
      esp_restart();
    } else {
      request->redirect("/ha");
    }
  }
};

inline void init_ha_web(esphome::web_server_base::WebServerBase *base) {
  static HaFormHandler ha_form;
  static HaSaveHandler ha_save;
  base->add_handler_without_auth(&ha_form);
  base->add_handler_without_auth(&ha_save);
}

// ==============================================================================
// /general — системная страница: инфо + уровень логов + OLED + экспорт/импорт +
// перезагрузка. Динамика тянется JS-поллингом /general/info (JSON генерирует
// колбэк из YAML).
// ==============================================================================
inline std::string build_general_page() {
  int lvl = nvs_get_int_("loglvl", 3);
  static const char *const LEVELS[8] = {"NONE", "ERROR", "WARN", "INFO", "CONFIG", "DEBUG", "VERBOSE", "VERY_VERBOSE"};
  std::string p = page_head("Система", "general");
  p += "<h3>Система</h3><fieldset><legend>Датчик / плата / сеть</legend>"
       "<table id='info' style='width:100%'><tr><td class='hint'>загрузка...</td></tr></table></fieldset>"
       "<fieldset><legend>Логирование</legend>"
       "<form method='POST' action='/general/loglevel'>"
       "<div class='field' style='margin-top:0'><span class='flabel'>Уровень</span>"
       "<span class='fctrl'><select name='lvl'>";
  for (int i = 0; i <= 7; i++) {
    p += "<option value='" + std::to_string(i) + "'" + (i == lvl ? " selected" : "") + ">" + LEVELS[i] + "</option>";
  }
  p += "</select></span></div>"
       "<p class='hint'>Применяется сразу и сохраняется. Уровни выше DEBUG ограничены прошивкой. Сами логи "
       "смотрите через <code>esphome logs</code> или кнопку «Logs» в дашборде — здесь их не видно, это только "
       "переключатель уровня.</p>"
       "<div class='actions'><button type='submit'>Применить</button></div>"
       "</form></fieldset>"
       "<fieldset><legend>Экран (OLED)</legend>"
       "<form method='POST' action='/general/oled'>"
       "<div class='field' style='margin-top:0'><span class='flabel'></span>"
       "<span class='fctrl'><label style='margin:0'><input type='checkbox' name='on' value='1'" +
       std::string(oled_on ? " checked" : "") +
       "> Включён</label></span></div>"
       "<p class='hint'>Выключите, если экран мешает ночью (например, датчик стоит у кровати).</p>"
       "<div class='actions'><button type='submit'>Применить</button></div>"
       "</form></fieldset>"
       "<fieldset><legend>Резервная копия зон</legend>"
       "<p class='hint'>Конфигурация зон живёт только в памяти этой платы. Скачайте JSON перед заменой платы"
       " или для переноса на другой такой же датчик.</p>"
       "<textarea id='imp' rows='4' placeholder='Вставьте сюда ранее скачанный JSON и нажмите "
       "Импортировать'></textarea>"
       "<div class='actions'><span id='impmsg'></span>"
       "<a class='btn' href='/general/export' download='hsens-zones-backup.json'>Скачать JSON</a>"
       "<button type='button' onclick='doImport()'>Импортировать</button></div>"
       "</fieldset>"
       "<fieldset><legend>Обслуживание</legend>"
       "<form method='POST' action='/general/reboot' onsubmit='return confirm(\"Перезагрузить ESP?\");'>"
       "<div class='actions'><button type='submit'>Перезагрузить ESP</button></div></form></fieldset>";
  p += R"JS(<script>
function row(k,v){ return '<tr><td style="text-align:left">'+k+'</td><td style="text-align:left">'+v+'</td></tr>'; }
function upd(){
  fetch('/general/info').then(function(r){return r.json();}).then(function(j){
    var t='';
    t+=row('Устройство', j.name+' (v'+j.fw+')');
    t+=row('ESPHome', j.esphome);
    t+=row('Плата', j.board);
    t+=row('MAC', j.mac);
    t+=row('IP', j.ip);
    t+=row('WiFi RSSI', j.rssi+' дБм');
    t+=row('Аптайм', Math.floor(j.up/86400)+'д '+Math.floor(j.up%86400/3600)+'ч '+Math.floor(j.up%3600/60)+'м '+(j.up%60)+'с');
    t+=row('Свободная память', Math.round(j.heap/1024)+' КБ (мин. '+Math.round(j.heap_min/1024)+' КБ)');
    t+=row('Причина последнего сброса', j.reset);
    t+=row('Переподключений WiFi (с загрузки)', j.wifi_disc);
    t+=row('Переподключений MQTT (с загрузки)', j.mqtt_disc);
    t+=row('Аварийных перезагрузок (всего)', j.crash_count);
    t+=row('Радар', j.radar? "<span class='ok'>на связи</span>" : "<span class='warn'>нет данных</span>");
    document.getElementById('info').innerHTML=t;
  }).catch(function(){});
}
setInterval(upd,2000); upd();
function doImport(){
  var raw=document.getElementById('imp').value;
  var body='data='+encodeURIComponent(raw);
  fetch('/general/import',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:body})
    .then(function(r){ if(!r.ok) throw 0; return r.text(); })
    .then(function(){ var m=document.getElementById('impmsg'); m.className='ok'; m.innerText='Импортировано, применено';
      setTimeout(function(){m.innerText='';},4000); })
    .catch(function(){ var m=document.getElementById('impmsg'); m.className='warn'; m.innerText='Ошибка импорта — проверьте формат JSON'; });
}
</script></body></html>)JS";
  return p;
}

class GeneralFormHandler : public esphome::web_server_idf::AsyncWebHandler {
 public:
  bool canHandle(esphome::web_server_idf::AsyncWebServerRequest *request) const override {
    char buf[esphome::web_server_idf::AsyncWebServerRequest::URL_BUF_SIZE];
    return request->method() == HTTP_GET && request->url_to(buf) == "/general";
  }
  void handleRequest(esphome::web_server_idf::AsyncWebServerRequest *request) override {
    request->send(200, "text/html; charset=utf-8", build_general_page().c_str());
  }
};

class GeneralInfoHandler : public esphome::web_server_idf::AsyncWebHandler {
 public:
  bool canHandle(esphome::web_server_idf::AsyncWebServerRequest *request) const override {
    char buf[esphome::web_server_idf::AsyncWebServerRequest::URL_BUF_SIZE];
    return request->method() == HTTP_GET && request->url_to(buf) == "/general/info";
  }
  void handleRequest(esphome::web_server_idf::AsyncWebServerRequest *request) override {
    std::string j = info_json_cb ? info_json_cb() : std::string("{}");
    request->send(200, "application/json", j.c_str());
  }
};

class LogLevelHandler : public esphome::web_server_idf::AsyncWebHandler {
 public:
  bool canHandle(esphome::web_server_idf::AsyncWebServerRequest *request) const override {
    char buf[esphome::web_server_idf::AsyncWebServerRequest::URL_BUF_SIZE];
    return request->method() == HTTP_POST && request->url_to(buf) == "/general/loglevel";
  }
  void handleRequest(esphome::web_server_idf::AsyncWebServerRequest *request) override {
    int lvl = atoi(get_param_or(request, "lvl", "3").c_str());
    if (lvl < 0)
      lvl = 0;
    if (lvl > 7)
      lvl = 7;
    nvs_put_int_("loglvl", lvl);
    apply_log_level();
    request->redirect("/general");
  }
};

class OledHandler : public esphome::web_server_idf::AsyncWebHandler {
 public:
  bool canHandle(esphome::web_server_idf::AsyncWebServerRequest *request) const override {
    char buf[esphome::web_server_idf::AsyncWebServerRequest::URL_BUF_SIZE];
    return request->method() == HTTP_POST && request->url_to(buf) == "/general/oled";
  }
  void handleRequest(esphome::web_server_idf::AsyncWebServerRequest *request) override {
    oled_on = request->hasParam("on");
    nvs_put_bool_("oled_on", oled_on);
    request->redirect("/general");
  }
};

// Экспорт: одна строка на зону "i|name|hold|pre|wb|pts" плюс строка home.
// Формат текстовый (не JSON-парсер на устройстве — незачем тащить лишний код),
// но выглядит и подаётся как JSON-массив строк, чтобы браузер/пользователь не
// путался и мог редактировать руками при необходимости.
inline std::string export_zones_json() {
  std::string j = "{\"home\":{\"wb\":" + std::string(home_wb_en ? "true" : "false") +
                  ",\"pre\":" + std::to_string(home_pre_s) + ",\"hold\":" + std::to_string(home_hold_s) +
                  "},\"zones\":[";
  for (size_t i = 0; i < NZONES; i++) {
    if (i)
      j += ",";
    j += "{\"nm\":\"" + js_esc(zones[i].name) + "\",\"ho\":" + std::to_string(zones[i].hold_s) +
         ",\"pr\":" + std::to_string(zones[i].pre_s) + ",\"wb\":" + (zones[i].wb_en ? "true" : "false") +
         ",\"excl\":" + (zones[i].excl ? "true" : "false") + ",\"pt\":\"" + encode_points(zones[i].pts) + "\"}";
  }
  j += "]}";
  return j;
}

// Простейший разбор нашего же формата экспорта (без внешней JSON-либы —
// строки заранее известны, парсим по меткам). Хрупко к произвольному JSON,
// но достаточно для round-trip "экспортировали этим же устройством/веткой
// -> импортировали обратно".
inline bool import_zones_json(const std::string &body) {
  auto find_num = [&](const std::string &key, size_t from) -> long {
    size_t p = body.find("\"" + key + "\":", from);
    if (p == std::string::npos)
      return -1;
    p += key.size() + 3;
    return atol(body.c_str() + p);
  };
  auto find_bool = [&](const std::string &key, size_t from) -> int {
    size_t p = body.find("\"" + key + "\":", from);
    if (p == std::string::npos)
      return -1;
    p += key.size() + 3;
    return body.compare(p, 4, "true") == 0 ? 1 : 0;
  };
  auto find_str = [&](const std::string &key, size_t from) -> std::string {
    size_t p = body.find("\"" + key + "\":\"", from);
    if (p == std::string::npos)
      return "";
    p += key.size() + 4;
    size_t e = body.find('"', p);
    if (e == std::string::npos)
      return "";
    return body.substr(p, e - p);
  };

  size_t home_pos = body.find("\"home\":");
  if (home_pos == std::string::npos)
    return false;
  bool h_wb = find_bool("wb", home_pos) == 1;
  long h_pre = find_num("pre", home_pos);
  long h_hold = find_num("hold", home_pos);
  nvs_put_bool_("home_wb", h_wb);
  nvs_put_int_("home_pre", h_pre < 0 ? 0 : (int) h_pre);
  nvs_put_int_("home_hold", h_hold < 10 ? 180 : (int) h_hold);

  size_t arr_pos = body.find("\"zones\":[");
  if (arr_pos == std::string::npos)
    return false;
  size_t pos = arr_pos;
  for (size_t i = 0; i < NZONES; i++) {
    size_t obj = body.find("{\"nm\"", pos);
    if (obj == std::string::npos)
      break;
    size_t obj_end = body.find('}', obj);
    if (obj_end == std::string::npos)
      break;
    std::string nm = find_str("nm", obj);
    long ho = find_num("ho", obj);
    long pr = find_num("pr", obj);
    bool wb_en = find_bool("wb", obj) == 1;
    bool excl = find_bool("excl", obj) == 1;
    std::string pt = find_str("pt", obj);
    save_zone(i, nm, decode_points(pt), (uint16_t) (ho < 0 ? 10 : ho), (uint16_t) (pr < 0 ? 0 : pr), wb_en, excl);
    pos = obj_end + 1;
  }
  return true;
}

class ExportHandler : public esphome::web_server_idf::AsyncWebHandler {
 public:
  bool canHandle(esphome::web_server_idf::AsyncWebServerRequest *request) const override {
    char buf[esphome::web_server_idf::AsyncWebServerRequest::URL_BUF_SIZE];
    return request->method() == HTTP_GET && request->url_to(buf) == "/general/export";
  }
  void handleRequest(esphome::web_server_idf::AsyncWebServerRequest *request) override {
    // Content-Disposition: attachment — иначе браузер просто открывает JSON
    // текстом на месте вместо того, чтобы сохранить его файлом (жалоба
    // пользователя: "при нажатии на сохранить в json перекидывает на
    // страницу, а не сохраняет в файл").
    auto *response = request->beginResponse(200, "application/json", export_zones_json());
    response->addHeader("Content-Disposition", "attachment; filename=\"hsens-zones-backup.json\"");
    request->send(response);
  }
};

class ImportHandler : public esphome::web_server_idf::AsyncWebHandler {
 public:
  ImportHandler(esphome::mqtt::MQTTClientComponent *mq, const char *dev) : mq_(mq), dev_(dev) {}
  bool canHandle(esphome::web_server_idf::AsyncWebServerRequest *request) const override {
    char buf[esphome::web_server_idf::AsyncWebServerRequest::URL_BUF_SIZE];
    return request->method() == HTTP_POST && request->url_to(buf) == "/general/import";
  }
  void handleRequest(esphome::web_server_idf::AsyncWebServerRequest *request) override {
    // web_server_idf (ESP-IDF backend) only parses POST bodies that are
    // application/x-www-form-urlencoded (see web_server_idf.cpp — anything
    // else logs "Only application/x-www-form-urlencoded supported" and is
    // dropped). So the JSON travels as a regular form field ("data=...",
    // url-encoded by the browser), same convention as /zones/save's "pts=".
    std::string body = get_param_or(request, "data", "");
    if (body.empty() || !import_zones_json(body)) {
      request->send(400, "text/plain; charset=utf-8", "Не удалось разобрать JSON");
      return;
    }
    load_all();
    publish_meta(mq_, dev_);
    request->send(200, "text/plain; charset=utf-8", "OK");
  }

 protected:
  esphome::mqtt::MQTTClientComponent *mq_;
  const char *dev_;
};

class RebootHandler : public esphome::web_server_idf::AsyncWebHandler {
 public:
  bool canHandle(esphome::web_server_idf::AsyncWebServerRequest *request) const override {
    char buf[esphome::web_server_idf::AsyncWebServerRequest::URL_BUF_SIZE];
    return request->method() == HTTP_POST && request->url_to(buf) == "/general/reboot";
  }
  void handleRequest(esphome::web_server_idf::AsyncWebServerRequest *request) override {
    request->send(200, "text/html; charset=utf-8",
                  "<html><head><meta charset='utf-8'><meta http-equiv='refresh' content='12;url=/general'></head>"
                  "<body style='font-family:sans-serif'><h3>Перезагрузка...</h3>"
                  "<p>Страница вернётся автоматически.</p></body></html>");
    delay(1000);
    esp_restart();
  }
};

inline void init_general_web(esphome::web_server_base::WebServerBase *base, esphome::mqtt::MQTTClientComponent *mq,
                             const char *dev) {
  static GeneralFormHandler g_form;
  static GeneralInfoHandler g_info;
  static LogLevelHandler g_lvl;
  static OledHandler g_oled;
  static ExportHandler g_export;
  static ImportHandler g_import(mq, dev);
  static RebootHandler g_reboot;
  base->add_handler_without_auth(&g_form);
  base->add_handler_without_auth(&g_info);
  base->add_handler_without_auth(&g_lvl);
  base->add_handler_without_auth(&g_oled);
  base->add_handler_without_auth(&g_export);
  base->add_handler_without_auth(&g_import);
  base->add_handler_without_auth(&g_reboot);
}

}  // namespace wbz
