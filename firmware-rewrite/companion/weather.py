"""Explicit-location forecast for the native HUD. No IP location guessing."""

import json
import math
from urllib.parse import urlencode
from urllib.request import urlopen


def condition(code):
    if code == 0:
        return "晴"
    if code in (1, 2, 3):
        return "多云" if code != 3 else "阴"
    if code in (45, 48):
        return "雾"
    if code in (51, 53, 55, 56, 57):
        return "毛毛雨"
    if code in (61, 63, 65, 66, 67, 80, 81, 82):
        return "雨"
    if code in (71, 73, 75, 77, 85, 86):
        return "雪"
    if code in (95, 96, 99):
        return "雷雨"
    return "未知天气"


def forecast(lat, lon, city):
    lat, lon = float(lat), float(lon)
    if not math.isfinite(lat + lon) or not -90 <= lat <= 90 or not -180 <= lon <= 180:
        raise ValueError("地点坐标不正确")
    query = urlencode(
        {
            "latitude": lat,
            "longitude": lon,
            "timezone": "auto",
            "current": "temperature_2m,weather_code",
            "hourly": "temperature_2m,precipitation_probability",
            "forecast_days": 2,
        }
    )
    with urlopen("https://api.open-meteo.com/v1/forecast?" + query, timeout=6) as response:
        data = json.loads(response.read(262144))
    current, hourly = data["current"], data["hourly"]
    stamp = current["time"]
    start = next((i for i, t in enumerate(hourly["time"]) if t >= stamp[:13] + ":00"), None)
    if start is None:
        raise ValueError("forecast lacks upcoming hours")
    indices = list(range(start, min(start + 12, len(hourly["time"])), 3))
    hourly_text = "　".join(
        f"{hourly['time'][i][11:13]}时 {round(hourly['temperature_2m'][i])}°" for i in indices
    )
    rain = any((p or 0) >= 60 for p in hourly["precipitation_probability"][start : start + 7])
    return [
        city or "所选地点",
        str(round(current["temperature_2m"])),
        condition(current["weather_code"]),
        "未来六小时有降水可能" if rain else "更新于 " + stamp[11:16],
        hourly_text,
    ]
