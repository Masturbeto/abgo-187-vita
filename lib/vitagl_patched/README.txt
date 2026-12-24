vitaGL (LGPL-2.1) at commit 74c5a4a with vitagl-64k-offset.patch applied.
Packed VBO attributes stored their absolute buffer offset in the 16-bit
SceGxmVertexAttribute.offset field; past 64 KB it was truncated and meshes
deep inside big shared VBOs (race scenery) exploded.
The lowest attribute offset now goes into the stream address instead.

Rebuild: git clone https://github.com/Rinnegatamante/vitaGL, git checkout 74c5a4a,
python vitagl_patch.py source/custom_shaders.c, python build_vitagl.py <vitaGL dir>
(built WITHOUT HAVE_SOFTFP_ABI, like the SDK's own libvitaGL.a).
libvitaGL.a goes in this folder; it is not in the repository.
