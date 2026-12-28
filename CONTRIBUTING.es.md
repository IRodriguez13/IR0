# Contribuir a IR0

Resumen en español de [CONTRIBUTING.md](CONTRIBUTING.md), que es la
versión que vale.

1. Hacé un fork en GitHub y clonalo.
2. Creá una rama desde `dev`, con un solo tema.
3. Compilá y probá: `make onboard` la primera vez, `make ctr` antes de cada
   pull request (termina en `CTR_OK`).
4. Abrí el pull request **contra `dev`, nunca contra `master`**. GitHub propone
   `master`: cambiá la rama de destino.
5. El mantenedor lo revisa, corre las pruebas largas y lo integra en `dev`. Sólo
   el mantenedor pasa los cambios de `dev` a `master`.

- Cada persona es autora de sus commits y los firma con su nombre:
  `git commit -s`.
- Los mensajes van en inglés. Las preguntas y los pull requests pueden ir en
  español.
- Un arreglo trae una prueba que falla sin él.
- Para dar crédito: `Suggested-by:`, `Reported-by:`, `Tested-by:`,
  `Reviewed-by:`, si la persona está de acuerdo. No hace falta un trailer por
  usar una herramienta: quien firma leyó el cambio y responde por él.
- Contá qué probaste y qué no pudiste probar.
