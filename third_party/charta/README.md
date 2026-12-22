# From Charta

These headers are copies from [Charta](https://github.com/KrasForge/Charta), commit
`eafafe510ec8fb51870755b03abc11b8566b6872`, under its MIT licence (`LICENSE`). Chora has two changes:

- `core/ecs/Registry.h`: `entityTable` and `resetTo`, to restore a world with the same entity handles.
- `core/detail/MiniJson.h`: documents nested deeper than 200 levels are refused.
