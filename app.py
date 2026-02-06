from flask import Flask, request, jsonify, render_template, redirect, url_for
from flask_sqlalchemy import SQLAlchemy
from datetime import datetime, date

import json

app = Flask(__name__)
app.config["SQLALCHEMY_DATABASE_URI"] = "sqlite:///workers.db"
app.config["SQLALCHEMY_TRACK_MODIFICATIONS"] = False
db = SQLAlchemy(app)

# ---------- MODELS ----------
class Worker(db.Model):
    id = db.Column(db.Integer, primary_key=True)
    name = db.Column(db.String(80))
    device_id = db.Column(db.String(80), unique=True)
    role = db.Column(db.String(80))
    phone = db.Column(db.String(20))
    blood_group = db.Column(db.String(10))
    emergency_contact = db.Column(db.String(120))
    fingerprint = db.Column(db.String(255))  # Fingerprint data or ID

class Zone(db.Model):
    id = db.Column(db.Integer, primary_key=True)
    name = db.Column(db.String(80))
    polygon_json = db.Column(db.Text)  # JSON list of [lat, lon]

class Assignment(db.Model):
    id = db.Column(db.Integer, primary_key=True)
    worker_id = db.Column(db.Integer, db.ForeignKey("worker.id"))
    zone_id = db.Column(db.Integer, db.ForeignKey("zone.id"))

class AttendanceLog(db.Model):
    id = db.Column(db.Integer, primary_key=True)
    worker_id = db.Column(db.Integer, db.ForeignKey("worker.id"))
    timestamp = db.Column(db.DateTime, default=datetime.utcnow)
    status = db.Column(db.String(20))  # "present" or "absent"
    lat = db.Column(db.Float)
    lon = db.Column(db.Float)

class HealthLog(db.Model):
    id = db.Column(db.Integer, primary_key=True)
    worker_id = db.Column(db.Integer, db.ForeignKey("worker.id"))
    timestamp = db.Column(db.DateTime, default=datetime.utcnow)
    heart_rate = db.Column(db.Integer)
    spo2 = db.Column(db.Integer)

class SOSEvent(db.Model):
    id = db.Column(db.Integer, primary_key=True)
    worker_id = db.Column(db.Integer, db.ForeignKey("worker.id"))
    timestamp = db.Column(db.DateTime, default=datetime.utcnow)
    lat = db.Column(db.Float)
    lon = db.Column(db.Float)
    message = db.Column(db.String(200))


# ---------- HELPERS ----------
def today_utc_start():
    """Start of the current UTC day, matching datetime.utcnow used in DB."""
    now = datetime.utcnow()
    return datetime(year=now.year, month=now.month, day=now.day)




# ---------- TAB 1: DASHBOARD ----------

@app.route("/")
def dashboard():
    today = today_utc_start()

    present_count = AttendanceLog.query.filter(
        AttendanceLog.timestamp >= today,
        AttendanceLog.status == "present"
    ).count()

    absent_count = AttendanceLog.query.filter(
        AttendanceLog.timestamp >= today,
        AttendanceLog.status == "absent"
    ).count()

    sos_count = SOSEvent.query.filter(
        SOSEvent.timestamp >= today
    ).count()

    last_logs = AttendanceLog.query.order_by(
        AttendanceLog.timestamp.desc()
    ).limit(20).all()

    return render_template(
        "dashboard.html",
        present_count=present_count,
        absent_count=absent_count,
        sos_count=sos_count,
        last_logs=last_logs,
        Worker=Worker,
    )




# ---------- TAB 2: WORK ASSIGN (MAP + ZONES) ----------
@app.route("/workassign")
def work_assign():
    zones = Zone.query.all()
    workers = Worker.query.all()
    assignments = Assignment.query.all()
    return render_template(
        "workassign.html",
        zones=zones,
        workers=workers,
        assignments=assignments,
        Worker=Worker
    )


# Save a polygon zone from JSON
@app.route("/api/save_zone", methods=["POST"])
def save_zone():
    data = request.get_json()
    name = data.get("name", "Zone")
    polygon = data.get("polygon")

    if not polygon:
        return jsonify({"error": "no polygon"}), 400

    z = Zone(name=name, polygon_json=json.dumps(polygon))
    db.session.add(z)
    db.session.commit()
    return jsonify({"ok": True, "zone_id": z.id})


# Assign worker to zone (form POST from UI)
@app.route("/assign_worker", methods=["POST"])
def assign_worker():
    worker_id = request.form.get("worker_id")
    zone_id = request.form.get("zone_id")

    if not worker_id or not zone_id:
        return redirect(url_for("work_assign"))

    # Remove old assignment of this worker (if any)
    Assignment.query.filter_by(worker_id=worker_id).delete()
    db.session.add(Assignment(worker_id=worker_id, zone_id=zone_id))
    db.session.commit()

    return redirect(url_for("work_assign"))


# ---------- TAB 3: WORKERS & HEALTH ----------
@app.route("/workers", methods=["GET", "POST"])
def worker_details():
    if request.method == "POST":
        name = request.form["name"]
        device_id = request.form["device_id"]
        role = request.form.get("role", "")
        phone = request.form.get("phone", "")
        blood_group = request.form.get("blood_group", "")
        emergency_contact = request.form.get("emergency_contact", "")
        fingerprint = request.form.get("fingerprint", "")

        w = Worker(
            name=name,
            device_id=device_id,
            role=role,
            phone=phone,
            blood_group=blood_group,
            emergency_contact=emergency_contact,
            fingerprint=fingerprint
        )
        db.session.add(w)
        db.session.commit()
        return redirect(url_for("worker_details"))

    workers = Worker.query.all()

    # latest health log per worker
    latest_health = {}
    for w in workers:
        h = HealthLog.query.filter_by(worker_id=w.id).order_by(
            HealthLog.timestamp.desc()
        ).first()
        latest_health[w.id] = h

    return render_template(
        "workers.html",
        workers=workers,
        latest_health=latest_health
    )


@app.route("/worker/<int:worker_id>/edit", methods=["POST"])
def edit_worker(worker_id):
    """Edit device_id and role for a worker."""
    w = Worker.query.get(worker_id)
    if not w:
        return redirect(url_for("worker_details"))
    
    device_id = request.form.get("device_id", "").strip()
    role = request.form.get("role", "").strip()
    
    # Check if device_id already exists (and it's not the same worker)
    if device_id and device_id != w.device_id:
        existing = Worker.query.filter_by(device_id=device_id).first()
        if existing:
            # If conflict, just redirect (you could add error handling)
            return redirect(url_for("worker_details"))
    
    if device_id:
        w.device_id = device_id
    w.role = role
    db.session.commit()
    return redirect(url_for("worker_details"))


@app.route("/worker/<int:worker_id>/delete", methods=["POST"])
def delete_worker(worker_id):
    """Delete a worker and all related logs."""
    w = Worker.query.get(worker_id)
    if not w:
        return redirect(url_for("worker_details"))
    
    # Delete related records
    AttendanceLog.query.filter_by(worker_id=worker_id).delete()
    HealthLog.query.filter_by(worker_id=worker_id).delete()
    SOSEvent.query.filter_by(worker_id=worker_id).delete()
    Assignment.query.filter_by(worker_id=worker_id).delete()
    
    db.session.delete(w)
    db.session.commit()
    return redirect(url_for("worker_details"))


@app.route("/stats")
def stats():
    # High-level totals (still used at top if you want)
    total_workers = Worker.query.count()
    total_zones = Zone.query.count()
    total_attendance = AttendanceLog.query.count()
    total_sos = SOSEvent.query.count()

    workers = Worker.query.all()
    per_worker = []
    marker_data = []

    for w in workers:
        present_count = AttendanceLog.query.filter_by(
            worker_id=w.id, status="present"
        ).count()
        absent_count = AttendanceLog.query.filter_by(
            worker_id=w.id, status="absent"
        ).count()
        sos_count = SOSEvent.query.filter_by(worker_id=w.id).count()

        last_health = HealthLog.query.filter_by(worker_id=w.id).order_by(
            HealthLog.timestamp.desc()
        ).first()
        last_att = AttendanceLog.query.filter_by(worker_id=w.id).order_by(
            AttendanceLog.timestamp.desc()
        ).first()

        hr = last_health.heart_rate if last_health else None
        spo2 = last_health.spo2 if last_health else None
        lat = last_att.lat if last_att else None
        lon = last_att.lon if last_att else None

        per_worker.append({
            "id": w.id,
            "name": w.name,
            "device_id": w.device_id,
            "present": present_count,
            "absent": absent_count,
            "sos": sos_count,
            "heart_rate": hr,
            "spo2": spo2,
            "lat": lat,
            "lon": lon,
        })

        if lat is not None and lon is not None:
            marker_data.append({
                "name": w.name,
                "device_id": w.device_id,
                "lat": lat,
                "lon": lon,
                "present": present_count,
                "absent": absent_count,
                "sos": sos_count,
            })

    # Data for charts
    worker_names = [w["name"] for w in per_worker]
    presents = [w["present"] for w in per_worker]
    absents = [w["absent"] for w in per_worker]
    soses = [w["sos"] for w in per_worker]

    return render_template(
        "stats.html",
        total_workers=total_workers,
        total_zones=total_zones,
        total_attendance=total_attendance,
        total_sos=total_sos,
        per_worker=per_worker,
        worker_names=worker_names,
        presents=presents,
        absents=absents,
        soses=soses,
        marker_data=marker_data,
    )


# ---------- TAB 5: ALERTS / SOS ----------
@app.route("/alerts")
def alerts():
    sos_list = SOSEvent.query.order_by(
        SOSEvent.timestamp.desc()
    ).limit(50).all()
    return render_template(
        "alerts.html",
        sos_list=sos_list,
        Worker=Worker
    )


# ---------- API: ATTENDANCE FROM ESP32 ----------
@app.route("/api/attendance", methods=["POST"])
def api_attendance():
    """
    ESP sends JSON:
    {
      "device_id": "...",
      "status": "present"/"absent",
      "lat": 11.111111,
      "lon": 77.777777,
      "heart_rate": 82,
      "spo2": 97
    }
    """
    data = request.get_json(force=True)
    device_id = data.get("device_id")

    if not device_id:
        return jsonify({"error": "device_id missing"}), 400

    worker = Worker.query.filter_by(device_id=device_id).first()
    if not worker:
        return jsonify({"error": "unknown device"}), 400

    log = AttendanceLog(
      worker_id=worker.id,
      status=data.get("status", "absent"),
      lat=data.get("lat"),
      lon=data.get("lon")
    )
    db.session.add(log)

    hr = data.get("heart_rate")
    spo2 = data.get("spo2")
    if hr is not None and spo2 is not None:
        db.session.add(HealthLog(
            worker_id=worker.id,
            heart_rate=hr,
            spo2=spo2
        ))

    db.session.commit()
    return jsonify({"ok": True})


# ---------- API: SOS FROM ESP32 ----------
@app.route("/api/sos", methods=["POST"])
def api_sos():
    """
    ESP sends JSON:
    {
      "device_id": "...",
      "lat": 11.11,
      "lon": 77.77,
      "message": "SOS button pressed"
    }
    """
    data = request.get_json(force=True)
    device_id = data.get("device_id")

    if not device_id:
        return jsonify({"error": "device_id missing"}), 400

    worker = Worker.query.filter_by(device_id=device_id).first()
    if not worker:
        return jsonify({"error": "unknown device"}), 400

    sos = SOSEvent(
        worker_id=worker.id,
        lat=data.get("lat"),
        lon=data.get("lon"),
        message=data.get("message", "SOS")
    )
    db.session.add(sos)
    db.session.commit()
    return jsonify({"ok": True})


# ---------- API: GET ZONE FOR DEVICE (optional for ESP) ----------
@app.route("/api/zone/<device_id>")
def api_zone(device_id):
    worker = Worker.query.filter_by(device_id=device_id).first()
    if not worker:
        return jsonify({"error": "unknown device"}), 400

    assign = Assignment.query.filter_by(worker_id=worker.id).first()
    if not assign:
        return jsonify({"error": "no zone"}), 400

    zone = Zone.query.get(assign.zone_id)
    return jsonify({"polygon": json.loads(zone.polygon_json)})


# ---------- MAIN ----------
if __name__ == "__main__":
    with app.app_context():
        db.create_all()
    # Run on all interfaces so ESP32 can reach it over LAN
    app.run(host="0.0.0.0", port=5000, debug=True)
