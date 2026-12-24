import os

from flask import Flask, jsonify, request, send_from_directory
from core.settings_store import SettingsStore
from core.state_manager import StateManager
from core.sequence_engine import SequenceEngine
from core.status_aggregator import StatusAggregator
from modules.dli_client import DigitalLoggersClient

HERE = os.path.dirname(os.path.abspath(__file__))
WEB_DIR = os.path.normpath(os.path.join(HERE, "..", "..", "web"))

app = Flask(__name__)

# Initialize Architecture
settings = SettingsStore(os.path.join(HERE, "settings.json"))
dli = DigitalLoggersClient()
state_manager = StateManager(settings, dli)
aggregator = StatusAggregator(dli, settings, state_manager)
sequence_engine = SequenceEngine(dli, settings, state_manager)

state_manager.set_aggregator(aggregator)
aggregator.start()

@app.route("/")
def index():
    return send_from_directory(WEB_DIR, "control-dashboard.html")

@app.route("/status")
def status():
    return jsonify(state_manager.get_json())

@app.route("/log")
def log():
    # The firmware serves its diagnostic ring buffer here.
    return "Simulator: no diagnostic log available.", 200, {"Content-Type": "text/plain"}

@app.before_request
def require_requested_with():
    # Same CSRF guard as the firmware: every POST needs X-Requested-With.
    if request.method == "POST" and not request.headers.get("X-Requested-With"):
        return "Missing X-Requested-With header (any value)", 403

# Power commands are POST-only, matching the firmware.
@app.route("/on", methods=["POST"])
def sequence_on():
    if state_manager.is_sequencing():
        return "A sequence is already running", 409
    sequence_engine.trigger_sequence("ON")
    return jsonify({"success": True})

@app.route("/off", methods=["POST"])
def sequence_off():
    if state_manager.is_sequencing():
        return "A sequence is already running", 409
    sequence_engine.trigger_sequence("OFF")
    return jsonify({"success": True})

@app.route("/rack/<int:index>/<cmd>", methods=["POST"])
def rack_control(index, cmd):
    racks = settings.get_racks()
    if not 0 <= index < len(racks):
        return "No such rack", 404
    if cmd.lower() not in ("on", "off"):
        return "Command must be 'on' or 'off'", 400
    success = dli.send_command(racks[index]["ip"], cmd.upper())
    state_manager.refresh_all()
    return jsonify({"success": success})

@app.route("/rack/<int:index>/outlet/<int:oid>/rename", methods=["POST"])
def rename_outlet(index, oid):
    racks = settings.get_racks()
    name = ((request.get_json(silent=True) or {}).get("name") or "").strip()
    if not 0 <= index < len(racks):
        return "No such rack", 404
    if not name or len(name) > 32:
        return "Name must be 1-32 characters", 400
    success = dli.set_outlet_name(racks[index]["ip"], oid, name)
    state_manager.refresh_all()
    if not success:
        return "Strip rejected the rename", 502
    return jsonify({"success": True})

@app.route("/save_config", methods=["POST"])
def save_config():
    new_racks = request.get_json(silent=True)
    if not isinstance(new_racks, list) or not 1 <= len(new_racks) <= 8:
        return "Configure between 1 and 8 racks", 400
    settings.save({"racks": new_racks})
    state_manager.refresh_all()
    return jsonify({"success": True})

if __name__ == "__main__":
    app.run(host="0.0.0.0", port=8003)
