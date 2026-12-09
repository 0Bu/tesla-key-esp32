"""Build the MQTT probe with fake RTOS and broker I/O for the host lifecycle test."""
from pathlib import Path
import sys

root = Path(__file__).resolve().parents[1]
http = (root / "main/http_config.cpp").read_text()
bridge = (root / "main/mqtt_ha.cpp").read_text()


def section(source, first, after):
    start = source.index(first)
    return source[start:source.index(after, start)]


Path(sys.argv[1]).write_text("\n".join((
    section(bridge, "enum class BridgeState", "// State topics"),
    section(bridge, "static bool pub(", "// Print the complete object"),
    section(bridge, "static bool mqtt_ha_ready_to_publish", "static void publisher_task"),
    section(bridge, "bool mqtt_ha_pause_for_probe", "bool mqtt_ha_configured"),
    section(http, "struct MqttProbeCtx {", "// SDK stop joins"),
    section(http, "static void finish_mqtt_probe", "[[gnu::noinline]] static esp_err_t apply_mqtt_submission_"),
)))
