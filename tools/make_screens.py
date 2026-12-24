"""Draws the installer screens (960x544 raw RGB).
Usage: python tools/make_screens.py <output dir>   (needs Pillow and Arial)"""
import sys, os
from PIL import Image, ImageDraw, ImageFont
F = 'C:/Windows/Fonts/'
def font(n, s): return ImageFont.truetype(F + n, s)
SCREENS = {
 'msg_noapk': ('Falta el APK del juego', (255, 214, 64), [
  'Copia el APK de Angry Birds Go! 1.8.7',
  'a esta carpeta de la memoria de la Vita:',
  '  ux0:data/abgo187/',
  'Puede tener cualquier nombre terminado en .apk.',
  'Después vuelve a abrir el juego: se instalará solo.']),
 'msg_badapk': ('El APK no es compatible', (255, 120, 100), [
  'El APK que encontré no es la versión 1.8.7',
  '(o está incompleto).',
  'Copia el APK correcto a ux0:data/abgo187/',
  'y borra el que no sirve.']),
 'msg_ioerror': ('No se pudo instalar', (255, 120, 100), [
  'Hubo un error al escribir los archivos del juego.',
  'Comprueba que queden al menos 1.5 GB libres',
  'en la memoria (ux0:) y vuelve a intentarlo.']),
}
out = sys.argv[1]
for name, (title, color, lines) in SCREENS.items():
    im = Image.new('RGB', (960, 544), (18, 24, 38)); d = ImageDraw.Draw(im)
    d.rounded_rectangle((60, 60, 900, 482), 22, fill=(30, 39, 62), outline=(74, 98, 150), width=3)
    d.text((100, 98), title, font=font('arialbd.ttf', 34), fill=color)
    for i, l in enumerate(lines): d.text((100, 168 + i * 41), l, font=font('arial.ttf', 26), fill=(235, 238, 245))
    d.text((100, 430), 'Pulsa X para salir', font=font('arial.ttf', 21), fill=(150, 160, 185))
    with open(os.path.join(out, name + '.rgb'), 'wb') as f: f.write(im.tobytes())
