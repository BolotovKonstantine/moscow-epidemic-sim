shader_type canvas_item;

// Точки жителей (#46): квадрат из четырёх вершин в положении жителя (меш участка готовит мост
// SimSession). UV.x = угол (±1) + 4 × (вид местонахождения + 16 × стадия болезни), UV.y = угол; цвет — из
// палитры по виду, а с by_stage — по стадии (#119), и все, кроме восприимчивых, крупнее.
// Радиус постоянен в пикселях.

uniform float radius_px = 1.8;
uniform float meters_per_pixel = 1.0;
uniform vec4 colors[16] : source_color;
uniform bool by_stage = false;
uniform float stage_scale = 1.6;
uniform vec4 stage_colors[16] : source_color;

varying vec2 corner;
varying vec4 tint;

void vertex() {
	float code = round(UV.x / 4.0);
	corner = vec2(UV.x - 4.0 * code, UV.y);
	int where = clamp(int(code), 0, 255) % 16;
	int stage = clamp(int(code), 0, 255) / 16;
	tint = by_stage ? stage_colors[stage] : colors[where];
	VERTEX += corner * radius_px * meters_per_pixel * (by_stage && stage > 0 ? stage_scale : 1.0);
}

void fragment() {
	if (length(corner) > 1.0) {
		discard;
	}
	COLOR = tint;
}
