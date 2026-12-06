"""
ac_page - a tiny ESP-IDF HTTP server that serves a custom single-page
AC remote UI directly from the ESP32, and proxies button presses to
the existing ESPHome switch entities (so the page and the command
endpoint share one origin -> no CORS, no mixed-content).

You stay entirely in ESPHome. This is compiled together with the rest
of your firmware by `esphome run`. No Arduino IDE involved.
"""
import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.const import CONF_ID, CONF_PORT, CONF_USERNAME, CONF_PASSWORD
from esphome.components import sensor, text_sensor, select, number

# This component starts its own esp_http_server. It depends on the
# web_server_idf stack that ESPHome already pulls in when web_server
# is enabled, so esp_http_server headers are available. We also mark
# the dependency on 'switch' so the referenced switches are compiled.
DEPENDENCIES = ["esp32", "network"]
AUTO_LOAD = []

ac_page_ns = cg.esphome_ns.namespace("ac_page")
ACPage = ac_page_ns.class_("ACPage", cg.Component)

# Map of the seven IR switches: URL command token -> switch id in YAML.
# The page calls /cmd?c=power etc.; the C++ looks up and presses it.
CONF_SWITCHES = "switches"
CONF_SENSORS = "sensors"
CONF_TEXT_SENSORS = "text_sensors"
CONF_TOGGLES = "toggles"
CONF_SELECTS = "selects"
CONF_NUMBERS = "numbers"

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(ACPage),
        cv.Optional(CONF_PORT, default=80): cv.port,
        cv.Optional(CONF_USERNAME, default=""): cv.string,
        cv.Optional(CONF_PASSWORD, default=""): cv.string,
        cv.Required(CONF_SWITCHES): cv.Schema(
            {cv.string: cv.use_id(cg.global_ns.class_("switch_::Switch"))}
        ),
        cv.Optional(CONF_SENSORS, default={}): cv.Schema(
            {cv.string: cv.use_id(sensor.Sensor)}
        ),
        cv.Optional(CONF_TEXT_SENSORS, default={}): cv.Schema(
            {cv.string: cv.use_id(text_sensor.TextSensor)}
        ),
        cv.Optional(CONF_TOGGLES, default={}): cv.Schema(
            {cv.string: cv.use_id(cg.global_ns.class_("switch_::Switch"))}
        ),
        cv.Optional(CONF_SELECTS, default={}): cv.Schema(
            {cv.string: cv.use_id(select.Select)}
        ),
        cv.Optional(CONF_NUMBERS, default={}): cv.Schema(
            {cv.string: cv.use_id(number.Number)}
        ),
    }
).extend(cv.COMPONENT_SCHEMA)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    cg.add(var.set_port(config[CONF_PORT]))
    cg.add(var.set_auth(config[CONF_USERNAME], config[CONF_PASSWORD]))

    # register each (token -> switch*) pair with the component
    for token, sw_id in config[CONF_SWITCHES].items():
        sw = await cg.get_variable(sw_id)
        cg.add(var.add_command(token, sw))

    # register readout sensors (key -> Sensor*) and text_sensors
    for key, s_id in config[CONF_SENSORS].items():
        s = await cg.get_variable(s_id)
        cg.add(var.add_sensor(key, s))
    for key, s_id in config[CONF_TEXT_SENSORS].items():
        s = await cg.get_variable(s_id)
        cg.add(var.add_text_sensor(key, s))
    for key, sw_id in config[CONF_TOGGLES].items():
        sw = await cg.get_variable(sw_id)
        cg.add(var.add_toggle(key, sw))
    for key, sel_id in config[CONF_SELECTS].items():
        sel = await cg.get_variable(sel_id)
        cg.add(var.add_select(key, sel))
    for key, num_id in config[CONF_NUMBERS].items():
        num = await cg.get_variable(num_id)
        cg.add(var.add_number(key, num))

    # esp_http_server lives in the esp_http_server IDF component, which
    # ESPHome's web_server_idf already enables. If you build WITHOUT
    # web_server, uncomment the next two lines to pull it in explicitly:
    #
    # from esphome.components.esp32 import add_idf_component
    # add_idf_component(name="esp_http_server")
