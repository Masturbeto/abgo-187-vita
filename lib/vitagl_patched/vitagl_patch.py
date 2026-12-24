import sys
p = sys.argv[1]
s = open(p, encoding='utf-8').read()
BS = '\\'

old_macro = ('#define handle_packed_vbo_attrib() ' + BS + '\n'
             '\tif (cur_vao->vertex_attrib_state & (1 << attr_idx)) { ' + BS + '\n'
             '\t\tattributes[i].offset = cur_vao->vertex_attrib_offsets[attr_idx]; ' + BS)
new_macro = ('#define handle_packed_vbo_attrib() ' + BS + '\n'
             '\tif (cur_vao->vertex_attrib_state & (1 << attr_idx)) { ' + BS + '\n'
             '\t\tattributes[i].offset = cur_vao->vertex_attrib_offsets[attr_idx] - vgl_packed_base(p); ' + BS)
assert s.count(old_macro) == 1, 'macro'
s = s.replace(old_macro, new_macro)

helper = '''/* abgo-vita: SceGxmVertexAttribute.offset is 16 bits. With all attributes in
 * one VBO the absolute buffer offset was stored there and got truncated past
 * 64 KB (meshes deep inside big shared VBOs exploded into spikes). Move the
 * lowest active attribute offset into the stream address instead. */
static inline __attribute__((always_inline)) uint32_t vgl_packed_base_impl(int attr_num, const uint8_t *attr_map) {
	uint32_t base = 0xFFFFFFFF;
	for (int k = 0; k < attr_num; k++) {
		uint8_t a = attr_map[k];
		if ((cur_vao->vertex_attrib_state & (1 << a)) && cur_vao->vertex_attrib_offsets[a] < base)
			base = cur_vao->vertex_attrib_offsets[a];
	}
	return base == 0xFFFFFFFF ? 0 : base;
}
#define vgl_packed_base(p) vgl_packed_base_impl((p)->attr_num, (const uint8_t *)(p)->attr_map)

'''
anchor = '#define disable_draw_attrib(i)'
assert s.count(anchor) == 1, 'anchor'
s = s.replace(anchor, helper + anchor)

reps = [
    ('ptrs[0] = (uint8_t *)target_vbo->ptr + first * stride;',
     'ptrs[0] = (uint8_t *)target_vbo->ptr + vgl_packed_base(p) + first * stride;'),
    ('ptrs[0] = (void *)target_vbo->ptr + lowest * streams[0].stride;',
     'ptrs[0] = (void *)target_vbo->ptr + vgl_packed_base(p) + lowest * streams[0].stride;'),
    ('ptrs[0] = (void *)target_vbo->ptr + first * streams[0].stride;',
     'ptrs[0] = (void *)target_vbo->ptr + vgl_packed_base(p) + first * streams[0].stride;'),
    ('ptrs[0] = (void *)target_vbo->ptr;',
     'ptrs[0] = (void *)target_vbo->ptr + vgl_packed_base(p);'),
]
for a, b in reps:
    n = s.count(a)
    print(n, a)
    assert n >= 1, a
    s = s.replace(a, b)
open(p, 'w', encoding='utf-8', newline='\n').write(s)
print('ok')
