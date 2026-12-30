#pragma once

#include <vector>

// Плоская геометрия маршрутов и зон кордона (#144, docs/cordon.md). Правила и порядок действий — как в
// эталоне game/sim/measures/cordon_planner.gd, поэтому результаты совпадают побитово.

namespace mesim {

// Точка плоскости в метрах (у пакета — сантиметры таблиц / 100).
struct RoutePoint {
	double x = 0.0;
	double y = 0.0;
};

double route_distance(const RoutePoint &a, const RoutePoint &b);

using Polygon = std::vector<RoutePoint>;  // выпуклый, против часовой стрелки

// Выпуклая оболочка от наименьшей точки (x, y); лишние точки на сторонах убраны.
Polygon convex_hull(std::vector<RoutePoint> points);
double polygon_area(const Polygon &polygon);
bool polygon_inside(const Polygon &polygon, const RoutePoint &p);  // граница — внутри
// Часть отрезка внутри многоугольника [t0, t1]; false — нет или только касание.
bool polygon_clip(const Polygon &polygon, const RoutePoint &a, const RoutePoint &b, double &t0, double &t1);
// Кратчайший путь между внешними точками вокруг многоугольника: короткая из двух сторон оболочки.
double polygon_around(const Polygon &polygon, const RoutePoint &a, const RoutePoint &b);
// Есть ли общая точка у двух выпуклых многоугольников.
bool polygons_overlap(const Polygon &a, const Polygon &b);

// Зона с описанным прямоугольником: точки и отрезки вдали от неё отбрасываются сразу.
struct WalkZone {
	Polygon polygon;
	double x0 = 0.0, y0 = 0.0, x1 = 0.0, y1 = 0.0;

	WalkZone() = default;
	explicit WalkZone(Polygon p);
	bool contains(const RoutePoint &p) const {
		return p.x >= x0 && p.x <= x1 && p.y >= y0 && p.y <= y1 && polygon_inside(polygon, p);
	}
	bool crosses(const RoutePoint &a, const RoutePoint &b) const;
};

} // namespace mesim
