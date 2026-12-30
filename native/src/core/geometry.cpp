#include "mesim/geometry.h"

#include <algorithm>
#include <cmath>
#include <utility>

#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF  // стороны границы одинаковы на всех процессорах
#endif

namespace mesim {

namespace {

double turn(const RoutePoint &a, const RoutePoint &b, const RoutePoint &p) {
	return (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x);
}

const RoutePoint &previous(const Polygon &polygon, size_t i) {
	return polygon[i == 0 ? polygon.size() - 1 : i - 1];
}

bool same(const RoutePoint &a, const RoutePoint &b) {
	return a.x == b.x && a.y == b.y;
}

} // namespace

Polygon convex_hull(std::vector<RoutePoint> points) {
	std::sort(points.begin(), points.end(), [](const RoutePoint &a, const RoutePoint &b) { return a.x != b.x ? a.x < b.x : a.y < b.y; });
	Polygon out;
	auto chain = [&](auto first, auto last) {
		const size_t start = out.size();
		for (auto it = first; it != last; ++it) {
			while (out.size() > start + 1 && turn(out[out.size() - 2], out.back(), *it) <= 0.0) {
				out.pop_back();
			}
			out.push_back(*it);
		}
		if (out.size() > start) {
			out.pop_back();
		}
	};
	chain(points.begin(), points.end());
	chain(points.rbegin(), points.rend());
	return out;
}

double polygon_area(const Polygon &polygon) {
	double sum = 0.0;
	for (size_t i = 0; i < polygon.size(); ++i) {
		const RoutePoint &a = previous(polygon, i);
		sum += a.x * polygon[i].y - polygon[i].x * a.y;
	}
	return sum / 2.0;
}

bool polygon_inside(const Polygon &polygon, const RoutePoint &p) {
	for (size_t i = 0; i < polygon.size(); ++i) {
		if (turn(previous(polygon, i), polygon[i], p) < 0.0) {
			return false;
		}
	}
	return true;
}

bool polygon_clip(const Polygon &polygon, const RoutePoint &a, const RoutePoint &b, double &t0, double &t1) {
	t0 = 0.0;
	t1 = 1.0;
	for (size_t i = 0; i < polygon.size(); ++i) {
		const double from = turn(previous(polygon, i), polygon[i], a);
		const double to = turn(previous(polygon, i), polygon[i], b);
		if (from <= 0.0 && to <= 0.0) {
			return false;
		}
		if (from < 0.0) {
			t0 = std::max(t0, from / (from - to));
		} else if (to < 0.0) {
			t1 = std::min(t1, from / (from - to));
		}
	}
	return t0 < t1;
}

double polygon_around(const Polygon &polygon, const RoutePoint &a, const RoutePoint &b) {
	std::vector<RoutePoint> points = polygon;
	points.push_back(a);
	points.push_back(b);
	const Polygon ring = convex_hull(std::move(points));
	const size_t n = ring.size();
	size_t from = 0, to = 0;
	while (from < n && !same(ring[from], a)) {
		++from;
	}
	while (to < n && !same(ring[to], b)) {
		++to;
	}
	if (from == n || to == n) {
		return route_distance(a, b);  // отрезок зону не пересекает
	}
	double one = 0.0, whole = 0.0;
	size_t i = from;
	do {
		const size_t next = (i + 1) % n;
		whole += route_distance(ring[i], ring[next]);
		i = next;
	} while (i != from);
	while (i != to) {
		const size_t next = (i + 1) % n;
		one += route_distance(ring[i], ring[next]);
		i = next;
	}
	return std::min(one, whole - one);
}

// Разделяющая прямая проходит по стороне одной из зон.
bool polygons_overlap(const Polygon &a, const Polygon &b) {
	for (const auto &[p, q] : { std::pair<const Polygon &, const Polygon &>(a, b), std::pair<const Polygon &, const Polygon &>(b, a) }) {
		for (size_t i = 0; i < p.size(); ++i) {
			const RoutePoint &from = previous(p, i), &to = p[i];
			if (std::all_of(q.begin(), q.end(), [&](const RoutePoint &x) { return turn(from, to, x) < 0.0; })) {
				return false;
			}
		}
	}
	return true;
}

WalkZone::WalkZone(Polygon p) : polygon(std::move(p)) {
	if (polygon.empty()) {
		return;
	}
	x0 = x1 = polygon[0].x;
	y0 = y1 = polygon[0].y;
	for (const RoutePoint &v : polygon) {
		x0 = std::min(x0, v.x);
		x1 = std::max(x1, v.x);
		y0 = std::min(y0, v.y);
		y1 = std::max(y1, v.y);
	}
}

bool WalkZone::crosses(const RoutePoint &a, const RoutePoint &b) const {
	if (std::max(a.x, b.x) < x0 || std::min(a.x, b.x) > x1 || std::max(a.y, b.y) < y0 || std::min(a.y, b.y) > y1) {
		return false;
	}
	double t0, t1;
	return polygon_clip(polygon, a, b, t0, t1);
}

} // namespace mesim
