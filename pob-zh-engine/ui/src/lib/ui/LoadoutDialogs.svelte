<!-- 配裝組合(Build.lua 的 loadout 下拉)的共用部分:讀清單、選取、新增對話框,以及
     新版 POB「Manage Loadouts」的管理對話框。下拉本身由各主題自己排。 -->
<script lang="ts">
  import { untrack } from "svelte";
  import { api, type LoadoutList } from "$lib/bridge";
  import { t } from "$lib/i18n";
  import { app } from "$lib/state.svelte";

  let { loadouts = $bindable(null) }: { loadouts?: LoadoutList | null } = $props();

  let loadedRev = "";
  let manage = $state(false);
  let sel = $state(0); // a managed loadout's row, 0 = none
  let nameDialog = $state<{ op: "new" | "copy" | "rename"; row?: number; title: string; taken?: boolean } | null>(null);

  let error = $state(""); // why the last manage button did nothing; the status bar is under the dialog

  const rows = $derived(loadouts?.entries.filter((e) => e.row) ?? []);
  const selName = $derived(rows.find((e) => e.row === sel)?.label ?? "");

  $effect(() => {
    const rev = app.dataRev;
    if (!app.loaded || rev === loadedRev) return;
    loadedRev = rev;
    untrack(async () => {
      try {
        loadouts = await api.listLoadouts();
      } catch {
        loadouts = null;
      }
    });
  });

  async function done(r: LoadoutList) {
    loadouts = r;
    await app.refresh();
  }

  /** A pick in the drop-down, by entry index. */
  export async function pick(index: number) {
    const e = loadouts?.entries.find((x) => x.index === index);
    if (!e) return;
    if (e.action === "new") {
      nameDialog = { op: "new", title: "" };
    } else if (e.action === "manage") {
      sel = rows.find((x) => x.index === loadouts?.selIndex)?.row ?? 0;
      error = "";
      manage = true;
    } else {
      const r = await app.run(() => api.selectLoadout(index));
      if (r) await done(r);
    }
  }

  // Svelte's autofocus gives way to the button or drop-down that opened the dialog
  function focusAll(el: HTMLInputElement) {
    el.focus();
    el.select();
  }

  async function nameOk() {
    const d = nameDialog;
    const title = d?.title.trim();
    if (!d || !title || app.busy > 0) return;
    const r = await app.run(() => api.loadoutOp({ op: d.op, row: d.row, title }));
    if (r?.nameTaken) {
      d.taken = true;
      return;
    }
    nameDialog = null;
    error = r ? "" : (app.error ?? "");
    if (!r) return;
    await done(r);
    sel = rows.find((e) => e.label === title)?.row ?? 0;
  }

  async function del() {
    if (!sel || !confirm(t("bar.loadoutDeleteConfirm", { name: selName }))) return;
    const r = await app.run(() => api.loadoutOp({ op: "delete", row: sel }));
    error = r ? "" : (app.error ?? "");
    if (!r) return;
    sel = 0;
    await done(r);
  }
</script>

{#if manage}
  <div class="modal" role="dialog" aria-modal="true" aria-label={t("bar.manageLoadouts")}>
    <div class="dialog wide">
      <div class="label">{t("bar.manageLoadouts")}</div>
      <div class="rows" role="listbox" aria-label={t("bar.manageLoadouts")}>
        {#each rows as e (e.row)}
          <!-- svelte-ignore a11y_click_events_have_key_events -->
          <div class="row" class:sel={sel === e.row} role="option" aria-selected={sel === e.row} tabindex="0"
            onclick={() => (sel = e.row!)} ondblclick={() => void pick(e.index)}>
            <span>{e.label}</span>
            {#if e.index === loadouts?.selIndex}<span class="cur">{t("tree.specCurrent")}</span>{/if}
          </div>
        {/each}
      </div>
      <div class="btns">
        <button class="btn sm" disabled={app.busy > 0} onclick={() => (nameDialog = { op: "new", title: t("bar.newLoadoutName") })}>{t("tree.specNew")}</button>
        <button class="btn sm" disabled={!sel || app.busy > 0} onclick={() => (nameDialog = { op: "copy", row: sel, title: selName })}>{t("tree.specCopy")}</button>
        <button class="btn sm" disabled={!sel || app.busy > 0} onclick={() => (nameDialog = { op: "rename", row: sel, title: selName })}>{t("tree.specRename")}</button>
        <button class="btn sm danger" disabled={!sel || rows.length <= 1 || app.busy > 0} onclick={del}>{t("tree.specDelete")}</button>
        <span class="grow"></span>
        <button class="btn primary sm" onclick={() => (manage = false)}>{t("tree.done")}</button>
      </div>
      {#if error}<p class="bad">{error}</p>{/if}
    </div>
  </div>
{/if}

{#if nameDialog}
  {@const kind = nameDialog.op === "rename" ? "renameLoadout" : nameDialog.op === "copy" ? "copyLoadout" : "newLoadout"}
  <div class="modal top" role="dialog" aria-modal="true" aria-label={t(`bar.${kind}`)}>
    <div class="dialog">
      <div class="label">{t(`bar.${kind}`)}</div>
      <p class="dim">{t(`bar.${kind}Hint`)}</p>
      <input class="input" use:focusAll bind:value={nameDialog.title} oninput={() => nameDialog && (nameDialog.taken = false)} onkeydown={(e) => e.key === "Enter" && nameOk()} />
      {#if nameDialog.taken}<p class="bad">{t("bar.loadoutNameTaken")}</p>{/if}
      <div class="btns">
        <button class="btn ghost" onclick={() => (nameDialog = null)}>{t("tree.cancel")}</button>
        <button class="btn primary" disabled={!nameDialog.title.trim() || app.busy > 0} onclick={nameOk}>OK</button>
      </div>
    </div>
  </div>
{/if}

<style>
  .modal {
    position: fixed;
    inset: 0;
    z-index: 200;
    display: grid;
    place-items: center;
    background: var(--backdrop);
  }
  .modal.top {
    z-index: 210;
  }
  .dialog {
    width: min(400px, calc(100vw - 32px));
    display: flex;
    flex-direction: column;
    gap: 10px;
    padding: 18px 20px;
    background: var(--surface-1);
    border: 1px solid var(--edge-1);
    border-radius: var(--radius-m);
  }
  .dialog.wide {
    width: min(560px, calc(100vw - 32px));
  }
  .dialog p {
    margin: 0;
  }
  .rows {
    min-height: 120px;
    max-height: 320px;
    overflow: auto;
    border: 1px solid var(--edge-0);
    border-radius: 4px;
  }
  .row {
    display: flex;
    align-items: center;
    gap: 8px;
    padding: 5px 10px;
    cursor: default;
  }
  .row:hover {
    background: var(--surface-2);
  }
  .row.sel {
    background: color-mix(in srgb, var(--gold) 18%, transparent);
  }
  .cur {
    font-size: var(--fs-xs);
    color: var(--gold);
  }
  .btns {
    display: flex;
    flex-wrap: wrap;
    align-items: center;
    justify-content: flex-end;
    gap: 6px;
  }
  .grow {
    flex: 1;
  }
  .bad {
    color: var(--bad);
  }
</style>
