# Angry Birds Go! 1.8.7 para PS Vita

Port de Angry Birds Go! 1.8.7 (Android) a PS Vita. Es un loader: carga la
librería del juego (`libABK.so`) y le da lo que espera de Android.
No incluye el juego, necesitas tu propio APK.

## Instalar

Necesitas HENkaku/Ensō, `kubridge.skprx`, `libshacccg.suprx` y unos 1.5 GB libres en `ux0:`.

1. Instala `AngryBirdsGo187.vpk`.
2. Copia el APK a `ux0:data/abgo187/`.
3. Abre el juego y espera a que termine de instalarse.

El primer arranque tarda más. Después puedes borrar el APK.

Los mundos 2 a 6 vienen dentro de `assets/data.save` en las versiones "Full
Assets" del APK, y la pista del mundo 1 está en el OBB
(`main.226.com.rovio.angrybirdsgo.obb`). `tools/make_apk187.py` junta todo
en un solo APK que el instalador sabe desempaquetar:

```sh
python tools/make_apk187.py juego.apk main.226.com.rovio.angrybirdsgo.obb abgo187.apk --datazip data.zip
```

`data.zip` es el `data.save` ya descifrado (es un ZIP cifrado con AES-128-CBC;
la clave no está en este repositorio). También se puede pasar `--key` y `--iv`
en hexadecimal para que el script lo descifre.

## Cambios respecto al juego original

- Funciona sin conexión: sin descargas, anuncios ni analítica.
- Todos los mundos se abren al terminar el capítulo 1.
- Las monedas cuentan 1.5 veces y la energía no se agota.

## Controles

| | Menús | Carrera |
|---|---|---|
| Cruceta / stick | mover el cursor | girar |
| X | tocar | habilidad |
| O | atrás | resortera (mantener y apuntar) |
| L / R | cambiar de página | girar |
| START | | pausa |

SELECT cambia entre los dos modos. La pantalla táctil funciona siempre.

## Compilar

Con VitaSDK softfp en `C:\vitasdk-softfp` (o en `VITASDK_SOFTFP`), Git Bash y Python 3.
Primero hay que compilar vitaGL como explica `lib/vitagl_patched/README.txt`. Luego:

```sh
./build_opensles.sh
./build.sh
python tools/make_vpk.py
```

## Créditos

- Rovio y Exient: Angry Birds Go!
- [so_util](https://github.com/Rinnegatamante/so_util), [vitaGL](https://github.com/Rinnegatamante/vitaGL) y vitaShaRK
- [FalsoJNI](https://github.com/v-atamanenko/FalsoJNI)
- OpenSL ES para Vita, de frangarcj

Licencias en [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) y `licenses/`. Proyecto de fans, sin relación con Rovio, Exient ni Sony.
