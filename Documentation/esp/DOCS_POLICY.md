# Política documental de IR0

La documentación canónica del kernel está en inglés, bajo `Documentation/`.
Las traducciones operativas y de arquitectura viven en `Documentation/esp/`.

Cada cambio en una fachada, ABI, proveedor, flujo de build o prueba debe revisar
el documento canónico más cercano y su traducción si existe. Las traducciones
deben describir el comportamiento implementado, no promesas futuras.

No todos los documentos necesitan traducción: changelogs, planes históricos y
registros internos pueden permanecer sólo en inglés. La ausencia de un archivo
en `esp/` es intencional cuando la página canónica lo indica o cuando no aporta
valor traducirla todavía.

Los README de subárbol deben ser mapas breves de propósito, límites, entradas,
invariantes y validación. El detalle largo pertenece a documentos enfocados o a
los capítulos de `Documentation/mandocs/`.
