#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.11"
# dependencies = ["icalendar>=6.1,<8", "psutil>=6.1,<8"]
# ///

"""LAN JSON service for the ESP32 desk display."""

from __future__ import annotations

import argparse
import json
import os
import socket
import threading
import time
import urllib.parse
import urllib.request
import unicodedata
from datetime import date, datetime, time as datetime_time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any
from zoneinfo import ZoneInfo

import psutil
from icalendar import Calendar

from pc_config import (
    ICS_URL,
    WEATHER_CITY,
    WEATHER_LATITUDE,
    WEATHER_LONGITUDE,
    WEATHER_TIMEZONE,
)

AGENT_STATUS_DIRECTORY = Path(
    os.environ.get("XDG_CACHE_HOME", Path.home() / ".cache")
) / "pi-agent-status"
AGENT_STALE_SECONDS = 30
PI_AUTH_PATH = Path(
    os.environ.get("PI_AUTH_PATH", Path.home() / ".pi" / "agent" / "auth.json")
)
CODEX_USAGE_URL = "https://chatgpt.com/backend-api/wham/usage"

WEATHER_NAMES = {
    0: "Clear",
    1: "Mostly clear",
    2: "Partly cloudy",
    3: "Cloudy",
    45: "Fog",
    48: "Icy fog",
    51: "Light drizzle",
    53: "Drizzle",
    55: "Heavy drizzle",
    61: "Light rain",
    63: "Rain",
    65: "Heavy rain",
    71: "Light snow",
    73: "Snow",
    75: "Heavy snow",
    80: "Rain showers",
    81: "Rain showers",
    82: "Heavy showers",
    95: "Thunderstorm",
    96: "Storm and hail",
    99: "Storm and hail",
}

_cache_lock = threading.Lock()
_cache: dict[str, tuple[float, Any]] = {}
_network_lock = threading.Lock()
_last_network = (time.monotonic(), psutil.net_io_counters())


def cached(name: str, max_age: float, loader: Any, fallback: Any) -> Any:
    now = time.monotonic()
    with _cache_lock:
        item = _cache.get(name)
        if item and now - item[0] < max_age:
            return item[1]
    try:
        value = loader()
    except Exception as error:  # Network data should never break /stats.
        print(f"{name}: {error}")
        return item[1] if item else fallback
    with _cache_lock:
        _cache[name] = (now, value)
    return value


def cpu_temperature() -> float:
    try:
        groups = psutil.sensors_temperatures()
    except (AttributeError, OSError):
        return 0.0
    for name in ("k10temp", "coretemp", "zenpower", "cpu_thermal"):
        values = [entry.current for entry in groups.get(name, []) if entry.current is not None]
        if values:
            return round(max(values), 1)
    return 0.0


def network_rates() -> tuple[float, float]:
    global _last_network
    now = time.monotonic()
    counters = psutil.net_io_counters()
    with _network_lock:
        previous_time, previous = _last_network
        _last_network = (now, counters)
    elapsed = max(now - previous_time, 0.001)
    down = max(0, counters.bytes_recv - previous.bytes_recv) / elapsed / 1_000_000
    up = max(0, counters.bytes_sent - previous.bytes_sent) / elapsed / 1_000_000
    return round(down, 1), round(up, 1)


def internet_latency_ms() -> int:
    started = time.monotonic()
    try:
        with socket.create_connection(("1.1.1.1", 443), timeout=0.8):
            return round((time.monotonic() - started) * 1000)
    except OSError:
        return -1


def display_text(value: str) -> str:
    """Convert Unicode into characters supported by the OLED's built-in font."""
    return unicodedata.normalize("NFKD", value).encode("ascii", "ignore").decode().strip()


def load_weather() -> dict[str, Any]:
    query = urllib.parse.urlencode({
        "latitude": WEATHER_LATITUDE,
        "longitude": WEATHER_LONGITUDE,
        "current": "temperature_2m,weather_code",
        "timezone": WEATHER_TIMEZONE,
    })
    request = urllib.request.Request(
        f"https://api.open-meteo.com/v1/forecast?{query}",
        headers={"User-Agent": "DeskGremlin/2.0"},
    )
    with urllib.request.urlopen(request, timeout=3) as response:
        current = json.load(response)["current"]
    code = int(current["weather_code"])
    return {
        "city": WEATHER_CITY,
        "temp": round(float(current["temperature_2m"])),
        "condition": WEATHER_NAMES.get(code, "Weather happened"),
    }


def calendar_datetime(value: date | datetime, local_zone: ZoneInfo) -> datetime:
    if isinstance(value, datetime):
        if value.tzinfo is None:
            return value.replace(tzinfo=local_zone)
        return value.astimezone(local_zone)
    return datetime.combine(value, datetime_time.min, tzinfo=local_zone)


def load_next_event() -> dict[str, Any]:
    if not ICS_URL:
        return {"title": "Calendar not configured", "when": ""}
    request = urllib.request.Request(ICS_URL, headers={"User-Agent": "DeskGremlin/2.0"})
    with urllib.request.urlopen(request, timeout=5) as response:
        calendar = Calendar.from_ical(response.read())

    zone = ZoneInfo(WEATHER_TIMEZONE)
    now = datetime.now(zone)
    events: list[tuple[datetime, bool, str]] = []
    for component in calendar.walk("VEVENT"):
        start_value = component.decoded("DTSTART")
        start = calendar_datetime(start_value, zone)
        end_property = component.get("DTEND")
        end = calendar_datetime(end_property.dt, zone) if end_property else start
        if end >= now:
            events.append((start, not isinstance(start_value, datetime), str(component.get("SUMMARY", "Event"))))
    if not events:
        return {"title": "No upcoming events", "when": ""}

    start, all_day, title = min(events, key=lambda event: event[0])
    if all_day:
        when = start.strftime("%a, all day")
    elif start.date() == now.date():
        when = f"Today {start:%H:%M}"
    elif start.date() == now.date().fromordinal(now.date().toordinal() + 1):
        when = f"Tomorrow {start:%H:%M}"
    else:
        when = start.strftime("%a %H:%M")
    return {"title": display_text(title), "when": when}


def usage_window_label(seconds: float) -> str:
    minutes = round(seconds / 60)
    if minutes == 10_080:
        return "Week"
    if minutes % 10_080 == 0:
        return f"{minutes // 10_080}w"
    if minutes % 1_440 == 0:
        return f"{minutes // 1_440}d"
    if minutes % 60 == 0:
        return f"{minutes // 60}h"
    return f"{minutes}m"


def codex_plan_label(plan: str) -> str:
    lowered = plan.lower()
    for marker, label in (
        ("business", "Business"),
        ("enterprise", "Enterprise"),
        ("team", "Team"),
        ("pro", "Pro"),
        ("plus", "Plus"),
        ("free", "Free"),
    ):
        if marker in lowered:
            return label
    return display_text(plan.replace("_", " ").replace("-", " ")).title()


def load_codex_usage() -> dict[str, Any]:
    auth = json.loads(PI_AUTH_PATH.read_text())
    credential = auth.get("openai-codex")
    if not isinstance(credential, dict):
        raise ValueError("Pi has no openai-codex credential")
    access_token = credential.get("access")
    if not isinstance(access_token, str) or not access_token:
        raise ValueError("Pi openai-codex credential has no access token")
    expires = credential.get("expires")
    if isinstance(expires, (int, float)) and expires <= time.time() * 1000:
        raise ValueError("Pi openai-codex access token has expired")

    request = urllib.request.Request(
        CODEX_USAGE_URL,
        headers={
            "Authorization": f"Bearer {access_token}",
            "User-Agent": "DeskGremlin/2.0",
        },
    )
    with urllib.request.urlopen(request, timeout=5) as response:
        body = response.read(65_537)
    if len(body) > 65_536:
        raise ValueError("Codex usage response is too large")
    payload = json.loads(body)
    if not isinstance(payload, dict):
        raise ValueError("Codex usage response is not an object")

    groups: list[tuple[str, Any]] = [("Codex", payload.get("rate_limit"))]
    for item in payload.get("additional_rate_limits") or []:
        if isinstance(item, dict):
            groups.append((str(item.get("limit_name") or "Model"), item.get("rate_limit")))

    now = time.time()
    windows: list[dict[str, Any]] = []
    for group, rate_limit in groups:
        if not isinstance(rate_limit, dict):
            continue
        for position in ("primary_window", "secondary_window"):
            window = rate_limit.get(position)
            if not isinstance(window, dict):
                continue
            try:
                used = min(100, max(0, round(float(window["used_percent"]))))
                seconds = float(window["limit_window_seconds"])
                resets_at = float(window["reset_at"])
            except (KeyError, TypeError, ValueError):
                continue
            windows.append({
                "group": display_text(group),
                "label": usage_window_label(seconds),
                "used": used,
                "remaining": 100 - used,
                "reset_minutes": max(0, round((resets_at - now) / 60)),
            })

    credits = payload.get("credits")
    credit_label = ""
    if isinstance(credits, dict):
        if credits.get("unlimited") is True:
            credit_label = "Unlimited credits"
        elif isinstance(credits.get("balance"), (int, float)):
            credit_label = f"{float(credits['balance']):.1f} credits"
        elif credits.get("has_credits") is True:
            credit_label = "Credits available"
        elif credits.get("has_credits") is False:
            credit_label = "No credits"

    return {
        "available": True,
        "plan": codex_plan_label(str(payload.get("plan_type") or "ChatGPT")),
        "windows": windows,
        "credits": credit_label,
    }


def agent_status() -> dict[str, Any]:
    """Read the heartbeat files written by the Desk Gremlin Pi extension."""
    now_ms = time.time() * 1000
    agents: list[dict[str, Any]] = []
    try:
        status_files = AGENT_STATUS_DIRECTORY.glob("*.json")
    except OSError:
        status_files = []

    for status_file in status_files:
        try:
            record = json.loads(status_file.read_text())
            age_seconds = (now_ms - float(record["updatedAt"])) / 1000
            state = str(record.get("state", "idle"))
            if age_seconds > AGENT_STALE_SECONDS or state == "stopped":
                continue

            tools = record.get("tools", [])
            tool = display_text(str(tools[0])) if isinstance(tools, list) and tools else ""
            model = str(record.get("model", "")).rsplit("/", 1)[-1]
            active_since = record.get("activeSince")
            running_seconds = (
                max(0, round((now_ms - float(active_since)) / 1000))
                if active_since is not None
                else 0
            )
            project = Path(str(record.get("cwd", ""))).name
            agents.append({
                "session_id": str(record.get("sessionId", "")),
                "name": display_text(str(record.get("name") or project or "pi")),
                "project": display_text(project),
                "state": state,
                "tool": tool,
                "model": display_text(model),
                "reasoning": display_text(str(record.get("reasoning", ""))),
                "running_seconds": running_seconds,
            })
        except (OSError, ValueError, TypeError, KeyError, json.JSONDecodeError):
            continue

    priority = {"waiting": 0, "working": 1, "thinking": 2, "idle": 3}
    agents.sort(key=lambda agent: (priority.get(agent["state"], 4), agent["name"].lower()))
    busy = sum(agent["state"] != "idle" for agent in agents)
    return {"busy": busy, "idle": len(agents) - busy, "items": agents}


def collect_stats() -> dict[str, Any]:
    cpu = round(psutil.cpu_percent(interval=0.08), 1)
    memory = psutil.virtual_memory()
    down, up = network_rates()
    local_now = datetime.now(ZoneInfo(WEATHER_TIMEZONE))
    return {
        "cpu": cpu,
        "cpu_temp": cpu_temperature(),
        "ram": round(memory.percent, 1),
        "ram_used_gb": round(memory.used / 1_000_000_000, 1),
        "ram_total_gb": round(memory.total / 1_000_000_000, 1),
        "disk": round(psutil.disk_usage(str(Path.home())).percent, 1),
        "net_down": down,
        "net_up": up,
        "uptime": int(time.time() - psutil.boot_time()),
        "ping_ms": internet_latency_ms(),
        "clock": local_now.strftime("%H:%M"),
        "date": local_now.strftime("%A, %b %d"),
        "weather": cached("weather", 600, load_weather, {"city": WEATHER_CITY, "temp": 0, "condition": "Unavailable"}),
        "calendar": cached("calendar", 60, load_next_event, {"title": "Calendar unavailable", "when": ""}),
        "agents": agent_status(),
        "codex_usage": cached(
            "codex_usage",
            300,
            load_codex_usage,
            {"available": False, "plan": "", "windows": [], "credits": ""},
        ),
        "timestamp": int(time.time()),
    }


class StatsHandler(BaseHTTPRequestHandler):
    server_version = "DeskGremlin/2.0"

    def do_GET(self) -> None:  # noqa: N802
        if self.path == "/stats":
            self.send_json(200, collect_stats())
        elif self.path == "/health":
            self.send_json(200, {"ok": True})
        else:
            self.send_json(404, {"error": "not found"})

    def send_json(self, status: int, body: dict[str, Any]) -> None:
        payload = json.dumps(body, separators=(",", ":")).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(payload)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        try:
            self.wfile.write(payload)
        except BrokenPipeError:
            pass

    def log_message(self, fmt: str, *args: object) -> None:
        print(f"{self.client_address[0]} {fmt % args}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="0.0.0.0")
    parser.add_argument("--port", type=int, default=8765)
    args = parser.parse_args()
    server = ThreadingHTTPServer((args.host, args.port), StatsHandler)
    print(f"Desk Gremlin stats: http://{args.host}:{args.port}/stats")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
