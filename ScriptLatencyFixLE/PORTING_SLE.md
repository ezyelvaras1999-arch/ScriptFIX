# Guia Técnico: Verificando RVAs e Offsets no `TESV.exe` (1.9.32.0)

Para ativar cada recurso no `TESV.exe` (base padrão `0x00400000`, RVA = `VA - 0x00400000`), preencha os valores em **`ScriptLatencyFixLE_Addresses.ini`** ou diretamente em `src/Versions.cpp`.

## Prioridade 1 — Maior impacto em PCs fracos (Levers)

1. **`Rollover` + `AdaptiveBudget`**
   - `aVmVtable` e `aVmUpdate`: resolvidos automaticamente pelo `SigScan.cpp` a partir de `g_vm`.
   - `aMsgSlice`: função interna chamada por `SkyrimVM::Update` para processar a fila de mensagens latentes (`ProcessLatentMessages` / slice de 45%).
   - `aSpinLock`: `BSSpinLock::Lock(const char*)`.
   - `aRollFloor`: constante `float` (`0.1f`) usada como piso mínimo da fatia.
   - Offsets em `SkyrimVM`: `vmMsgCount`, `vmFreezeLock`, `vmState`, `vmFreezeObj`, `vmLogger`.

2. **`NoStackDumps`**
   - `aOverstress`: endereço em `SkyrimVM::StatsEvent` onde o motor compara o tempo acumulado com `5000 ms` (`0x1388`) e `60000 ms` (`0xEA60`) para ativar a flag de stack dump.
   - Verifique os bytes exatos antes de atualizar `kDumpsSLE` em `src/Versions.cpp`.

3. **`ErrorSkipFormat`**
   - `aErrFormat`: função formatadora de erros da `BSScript::Internal::VirtualMachine`.
   - `aLogEnabled`: byte global de `Papyrus:bEnableLogging`.

## Prioridade 2 — `FastMode`

- `aLookupForm`: `LookupFormByID(uint32_t)`.
- `aJobSlot` / `aVmJob`: slot da tabela de jobs de `VMUpdateJob`.
- `aPush` / `aPushFn`: vtable de `BSTaskletManager` / `TaskQueue`.
- `aNativeCall` / `aCheckCall` / `aMarkCall`: call sites dentro de `AttemptFunctionCall` e `SetCallableFromTasklets`, verificando os opcodes exatos x86 antes de habilitar em `src/FastMode.cpp`.
