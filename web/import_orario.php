<?php
declare(strict_types=1);
namespace MRBS;

/*
 * Importazione controllata dell'orario delle aule (file .ics).
 * Fase 1: caricamento e anteprima (nessuna scrittura nel database).
 * Fase 2: conferma; le modifiche sono applicate in un'unica transazione.
 * Vedi functions_import_orario.inc per i dettagli e le impostazioni.
 */

use MRBS\Form\Form;

require "defaultincludes.inc";
require_once "mrbs_sql.inc";
require_once "functions_import_orario.inc";

const ORARIO_MAX_ROWS = 400;   // righe mostrate per tabella (il CSV le contiene tutte)


function h($s) : string
{
  return htmlspecialchars((string)$s, ENT_QUOTES, 'UTF-8');
}


function orario_get_options_from_form() : array
{
  $o = array(
    'room_mode'     => get_form_var('room_mode', 'string', 'auto'),
    'room_id'       => get_form_var('room_id', 'int', 0),
    'date_from'     => get_form_var('date_from', 'string', ''),
    'date_to'       => get_form_var('date_to', 'string', ''),
    'rounding'      => get_form_var('rounding', 'string', 'ora'),
    'name_format'   => get_form_var('name_format', 'string', 'completo'),
    'type'          => get_form_var('type', 'string', ''),
    'merge_same'    => (bool) get_form_var('merge_same', 'string', ''),
    'skip_holidays' => (bool) get_form_var('skip_holidays', 'string', ''),
    'delete_scope'  => get_form_var('delete_scope', 'string', 'file'),
    'chiusure'      => get_form_var('chiusure', 'string', ''),
  );
  return orario_sanitize_options($o);
}


function orario_hidden_options(array $opt) : string
{
  $html = '';
  foreach ($opt as $k => $v)
  {
    if (is_bool($v))
    {
      $v = $v ? '1' : '';
    }
    $html .= '<input type="hidden" name="' . h($k) . '" value="' . h($v) . "\">\n";
  }
  return $html;
}


// Legge il file caricato o scaricato da URL.  Restituisce il testo iCalendar o lancia un'eccezione.
function orario_read_input(array &$notes) : string   // restituisce il token del file salvato
{
  $source = get_form_var('source_type', 'string', 'file');
  if ($source === 'url')
  {
    $url = trim((string) get_form_var('url', 'string', ''));
    if (!filter_var($url, FILTER_VALIDATE_URL) || !preg_match('#^https?://#i', $url))
    {
      throw new \Exception("Indirizzo URL non valido (deve iniziare con http:// o https://).");
    }
    $ctx = stream_context_create(array('http' => array('timeout' => 30, 'follow_location' => 1)));
    $raw = @file_get_contents($url, false, $ctx, 0, 30*1024*1024);
    if ($raw === false)
    {
      throw new \Exception("Impossibile scaricare il calendario dall'URL indicato.");
    }
    return orario_store_upload($raw, basename(parse_url($url, PHP_URL_PATH) ?: 'calendario.ics'), $notes);
  }

  if (!isset($_FILES['upload_file']) || ($_FILES['upload_file']['error'] === UPLOAD_ERR_NO_FILE))
  {
    throw new \Exception("Nessun file selezionato.");
  }
  $f = $_FILES['upload_file'];
  if ($f['error'] !== UPLOAD_ERR_OK)
  {
    if (in_array($f['error'], array(UPLOAD_ERR_INI_SIZE, UPLOAD_ERR_FORM_SIZE), true))
    {
      throw new \Exception("Il file e' troppo grande (limite del server: " . ini_get('upload_max_filesize') . "). Prova a comprimerlo in ZIP.");
    }
    throw new \Exception("Caricamento del file non riuscito (codice " . $f['error'] . ").");
  }
  if (!is_uploaded_file($f['tmp_name']))
  {
    throw new \Exception("Caricamento del file non valido.");
  }
  $raw = file_get_contents($f['tmp_name']);
  if (($raw === false) || ($raw === ''))
  {
    throw new \Exception("Il file caricato e' vuoto.");
  }
  return orario_store_upload($raw, $f['name'], $notes);
}


function orario_room_label(array $rooms, ?int $room_id) : string
{
  if (!isset($room_id) || !isset($rooms[$room_id]))
  {
    return '—';
  }
  return h($rooms[$room_id]['room_name']) . ' <span class="orario-muted">(' . h($rooms[$room_id]['area_name']) . ')</span>';
}


function orario_render_form(array $opt, array $rooms) : void
{
  global $booking_types;

  echo "<form class=\"orario-form\" method=\"post\" enctype=\"multipart/form-data\" action=\"" . h(multisite(this_page())) . "\">\n";
  echo Form::getTokenHTML() . "\n";
  echo "<input type=\"hidden\" name=\"action\" value=\"analizza\">\n";

  echo "<fieldset><legend>1. File dell'orario</legend>\n";
  echo "<p><label><input type=\"radio\" name=\"source_type\" value=\"file\" checked> File .ics (oppure .zip con piu' file .ics)</label><br>\n";
  echo "<input type=\"file\" name=\"upload_file\" accept=\".ics,.zip,.gz,text/calendar,application/zip\"> ";
  echo "<span class=\"orario-muted\">max " . h(ini_get('upload_max_filesize')) . "</span></p>\n";
  echo "<p><label><input type=\"radio\" name=\"source_type\" value=\"url\"> Indirizzo URL del calendario</label><br>\n";
  echo "<input type=\"url\" name=\"url\" size=\"60\" placeholder=\"https://...\"></p>\n";
  echo "</fieldset>\n";

  echo "<fieldset><legend>2. Aule</legend>\n";
  echo "<p><label><input type=\"radio\" name=\"room_mode\" value=\"auto\"" . (($opt['room_mode'] === 'auto') ? ' checked' : '') . "> ";
  echo "<b>Automatica</b>: l'aula di ogni lezione e' letta dal file (campo LOCATION o testo \"Aula: ...\"). Va bene per il file di tutta la scuola.</label></p>\n";
  echo "<p><label><input type=\"radio\" name=\"room_mode\" value=\"fissa\"" . (($opt['room_mode'] === 'fissa') ? ' checked' : '') . "> ";
  echo "<b>Aula fissa</b>: il file contiene l'orario di una sola aula:</label> ";
  echo "<select name=\"room_id\"><option value=\"0\">— scegli l'aula —</option>\n";
  $current_area = null;
  foreach ($rooms as $room)
  {
    if ($room['area_name'] !== $current_area)
    {
      if (isset($current_area))
      {
        echo "</optgroup>\n";
      }
      $current_area = $room['area_name'];
      echo "<optgroup label=\"" . h($current_area) . "\">\n";
    }
    $sel = ($room['id'] === $opt['room_id']) ? ' selected' : '';
    echo "<option value=\"" . $room['id'] . "\"$sel>" . h($room['room_name']) . "</option>\n";
  }
  if (isset($current_area))
  {
    echo "</optgroup>\n";
  }
  echo "</select><br><span class=\"orario-muted\">Il programma verifica comunque che le aule indicate nel file corrispondano a quella scelta.</span></p>\n";
  echo "<p>Lezioni importate in precedenza e non piu' presenti nel file: rimuovile<br>\n";
  echo "<label><input type=\"radio\" name=\"delete_scope\" value=\"file\"" . (($opt['delete_scope'] === 'file') ? ' checked' : '') . "> solo nelle aule presenti nel file (consigliato)</label><br>\n";
  echo "<label><input type=\"radio\" name=\"delete_scope\" value=\"tutte\"" . (($opt['delete_scope'] === 'tutte') ? ' checked' : '') . "> in tutte le aule (solo se il file e' l'orario completo della scuola)</label><br>\n";
  echo "<span class=\"orario-muted\">Vengono considerate solo le lezioni importate dall'orario (UID con &laquo;" . h(orario_uid_marker()) . "&raquo;): le prenotazioni fatte a mano non vengono mai toccate.</span></p>\n";
  echo "</fieldset>\n";

  echo "<fieldset><legend>3. Periodo e opzioni</legend>\n";
  echo "<p>Importa le lezioni dal <input type=\"date\" name=\"date_from\" value=\"" . h($opt['date_from']) . "\" required> ";
  echo "al <input type=\"date\" name=\"date_to\" value=\"" . h($opt['date_to']) . "\" required> (compreso). ";
  echo "<span class=\"orario-muted\">Le lezioni gia' iniziate non vengono mai modificate.</span></p>\n";

  echo "<p>Orari: ";
  $roundings = array('ora' => "arrotonda all'ora piu' vicina (come l'import attuale)",
                     'slot' => "allinea agli intervalli dell'area MRBS",
                     'nessuno' => "usa gli orari esatti del file");
  foreach ($roundings as $k => $label)
  {
    echo "<label><input type=\"radio\" name=\"rounding\" value=\"$k\"" . (($opt['rounding'] === $k) ? ' checked' : '') . "> " . h($label) . "</label> &nbsp; ";
  }
  echo "</p>\n";

  echo "<p>Nome della prenotazione: ";
  echo "<label><input type=\"radio\" name=\"name_format\" value=\"completo\"" . (($opt['name_format'] === 'completo') ? ' checked' : '') . "> titolo completo del file</label> &nbsp; ";
  echo "<label><input type=\"radio\" name=\"name_format\" value=\"breve\"" . (($opt['name_format'] === 'breve') ? ' checked' : '') . "> breve (materia - classe)</label></p>\n";

  if (!empty($booking_types))
  {
    echo "<p>Tipo di prenotazione: <select name=\"type\">";
    foreach ($booking_types as $t)
    {
      echo "<option value=\"" . h($t) . "\"" . (($opt['type'] === $t) ? ' selected' : '') . ">" . h(get_type_vocab($t)) . "</option>";
    }
    echo "</select></p>\n";
  }

  echo "<p><label><input type=\"checkbox\" name=\"merge_same\" value=\"1\"" . ($opt['merge_same'] ? ' checked' : '') . "> ";
  echo "Unisci in una sola prenotazione le lezioni con lo stesso orario nella stessa aula (compresenze)</label><br>\n";
  echo "<label><input type=\"checkbox\" name=\"skip_holidays\" value=\"1\"" . ($opt['skip_holidays'] ? ' checked' : '') . "> ";
  echo "Salta le lezioni nei giorni festivi configurati in MRBS (\$holidays)</label></p>\n";
  echo "<p><label for=\"chiusure\"><b>Giorni senza lezione</b> (vacanze, chiusure): le lezioni in questi giorni non vengono importate.</label><br>\n";
  echo "<textarea id=\"chiusure\" name=\"chiusure\" rows=\"4\" cols=\"60\" placeholder=\"08/12/2026&#10;23/12/2026-06/01/2027&#10;2027-04-01..2027-04-06\">" . h($opt['chiusure']) . "</textarea><br>\n";
  echo "<span class=\"orario-muted\">Un giorno o un intervallo per riga. Il file EDT contiene le lezioni anche nei giorni di vacanza (es. 25 dicembre). Viene ricordato per le prossime importazioni.</span></p>\n";
  echo "</fieldset>\n";

  echo "<p><input type=\"submit\" class=\"submit\" value=\"Analizza il file (nessuna modifica)\"></p>\n";
  echo "</form>\n";
}


function orario_render_problems(array $occ) : string
{
  $html = '';
  foreach ($occ['problems'] as $p)
  {
    $cls = 'orario-' . $p['level'];
    $msg = h($p['msg']);
    // Link alle prenotazioni in conflitto
    $msg = preg_replace_callback('/id (\d+)\)/', function($m) {
      return '<a href="' . h(multisite('view_entry.php?id=' . $m[1])) . '" target="_blank">id ' . $m[1] . '</a>)';
    }, $msg);
    $html .= "<div class=\"$cls\">$msg</div>";
  }
  return $html;
}


function orario_render_occ_table(array $list, array $rooms, string $empty_text) : void
{
  if (empty($list))
  {
    echo "<p class=\"orario-muted\">" . h($empty_text) . "</p>\n";
    return;
  }
  echo "<table class=\"orario-table\"><thead><tr><th>Giorno e ora</th><th>Aula</th><th>Lezione</th><th>Riga</th><th>Dettagli</th></tr></thead><tbody>\n";
  $n = 0;
  foreach ($list as $occ)
  {
    if (++$n > ORARIO_MAX_ROWS)
    {
      echo "<tr><td colspan=\"5\" class=\"orario-muted\">... altre " . (count($list) - ORARIO_MAX_ROWS) . " righe: scarica il report CSV per l'elenco completo.</td></tr>\n";
      break;
    }
    $when = isset($occ['start']) ? orario_fmt_interval($occ['start'], $occ['end']) : '—';
    echo "<tr><td class=\"orario-nowrap\">" . h($when) . "</td>";
    echo "<td>" . (isset($occ['room_id']) ? orario_room_label($rooms, $occ['room_id']) : h($occ['location'] !== '' ? $occ['location'] : '—')) . "</td>";
    echo "<td>" . h($occ['name']) . "</td>";
    echo "<td>" . h($occ['line']) . "</td>";
    echo "<td>" . orario_render_problems($occ) . "</td></tr>\n";
  }
  echo "</tbody></table>\n";
}


// Serve il passo "Aule nel file" prima dell'anteprima?  Si' se qualche aula del file non e'
// ancora associata (o ignorata) oppure e' stata abbinata per somiglianza e va verificata.
// Dalla seconda importazione in poi, con tutte le aule gia' sistemate, si va diretti all'anteprima.
function orario_needs_room_step(array $plan) : bool
{
  foreach ($plan['room_mapping'] ?? array() as $r)
  {
    if (($r['calendar'] || $r['used']) &&
        ((!isset($r['id']) && ($r['method'] !== 'ignorata')) || ($r['method'] === 'simile')))
    {
      return true;
    }
  }
  return false;
}


function orario_render_mapping(array $plan, array $rooms, string $token, bool $step = false) : void
{
  if (empty($plan['room_mapping']))
  {
    return;
  }
  $rows = $plan['room_mapping'];
  $has_calendars = false;
  foreach ($rows as $r)
  {
    $has_calendars = $has_calendars || $r['calendar'];
  }
  if ($step && $has_calendars)
  {
    // Nell'elenco iniziale contano solo le aule dei calendari
    $rows = array_filter($rows, function($r) { return $r['calendar']; });
  }
  // Ordine: prima le aule associate a MRBS, poi quelle da verificare, poi le ignorate; poi per nome
  $rank = function($r) {
    if ($r['method'] === 'simile') return 1;
    if (isset($r['id'])) return 0;
    return ($r['method'] === 'ignorata') ? 3 : 2;
  };
  uasort($rows, function($a, $b) use ($rank) {
    return [!$a['calendar'], !$a['used'], $rank($a), mb_strtolower($a['text'])] <=> [!$b['calendar'], !$b['used'], $rank($b), mb_strtolower($b['text'])];
  });
  $problems = 0;
  foreach ($rows as $r)
  {
    if ($r['used'] && (!isset($r['id']) && ($r['method'] !== 'ignorata') || ($r['method'] === 'simile')))
    {
      $problems++;
    }
  }
  $labels = array(
    'esatto'      => array('ok', 'nome identico'),
    'associata'   => array('ok', 'associata da te'),
    'alias'       => array('ok', 'alias in config.inc.php'),
    'simile'      => array('avviso', 'nome simile: verifica'),
    'ignorata'    => array('info', 'ignorata'),
    'ambigua'     => array('errore', 'piu\' aule con questo nome'),
    'non trovata' => array('errore', 'non trovata'),
  );

  if ($step)
  {
    $n_ok = 0;
    foreach ($rows as $r)
    {
      $n_ok += isset($r['id']) ? 1 : 0;
    }
    echo "<h3>Passo 1 di 2: aule trovate nel file</h3>\n";
    echo "<p>Nel file ci sono <b>" . count($rows) . "</b> aule; <b>$n_ok</b> corrispondono a un'aula di MRBS" .
         ($problems ? ", <span class=\"orario-error\"><b>$problems</b> da verificare</span>" : '') . ". " .
         "Controlla gli abbinamenti: verranno importate solo le aule associate a un'aula MRBS. " .
         "Le aule che non si prenotano in MRBS lasciale su \"non trovata\" o scegli \"Ignora\". " .
         "Le scelte vengono ricordate per le prossime importazioni.</p>\n";
    echo "<div>\n";
  }
  else
  {
    echo "<details" . ($problems ? ' open' : '') . "><summary>Associazione aule (" . count($rows) . " nomi nel file" .
         ($problems ? ", <span class=\"orario-error\">$problems da verificare</span>" : '') . ")</summary>\n";
    echo "<p class=\"orario-muted\">Per ogni nome di aula presente nel file scegli l'aula di MRBS. Le scelte vengono salvate e " .
         "usate automaticamente nelle importazioni successive. Scegli \"Ignora\" per le aule che non si prenotano in MRBS.</p>\n";
  }
  echo "<form method=\"post\" action=\"" . h(multisite(this_page())) . "\">\n";
  echo Form::getTokenHTML() . "\n";
  echo "<input type=\"hidden\" name=\"action\" value=\"associa\">\n";
  echo "<input type=\"hidden\" name=\"token\" value=\"" . h($token) . "\">\n";
  echo orario_hidden_options($plan['options']);
  echo "<table class=\"orario-table\"><thead><tr><th>Nome nel file</th><th>Lezioni nel periodo</th><th>Aula MRBS</th><th>Esito</th></tr></thead><tbody>\n";
  $i = 0;
  foreach ($rows as $key => $r)
  {
    list($cls, $label) = $labels[$r['method']] ?? array('info', $r['method']);
    if (!$r['used'] && !isset($r['id']))
    {
      // Altra aula di una lezione con piu' aule: in questo file non serve
      $cls = 'info';
      $label .= " (altra aula, non importata da questo file)";
    }
    $current = isset($r['id']) ? $r['id'] : (($r['method'] === 'ignorata') ? -1 : 0);
    echo "<tr><td><b>" . h($r['text']) . "</b>" . ($r['calendar'] ? " <span class=\"orario-muted\">(aula del calendario)</span>" : '') . "</td>";
    echo "<td class=\"orario-num\">" . (int)$r['in_period'] . "</td><td>";
    echo "<input type=\"hidden\" name=\"map_key[$i]\" value=\"" . h($key) . "\">";
    echo "<select name=\"map_room[$i]\">";
    echo "<option value=\"0\"" . (($current === 0) ? ' selected' : '') . ">— automatica / non trovata —</option>";
    echo "<option value=\"-1\"" . (($current === -1) ? ' selected' : '') . ">Ignora (aula non gestita in MRBS)</option>";
    $area = null;
    foreach ($rooms as $room)
    {
      if ($room['area_name'] !== $area)
      {
        echo (isset($area) ? '</optgroup>' : '') . "<optgroup label=\"" . h($room['area_name']) . "\">";
        $area = $room['area_name'];
      }
      echo "<option value=\"" . $room['id'] . "\"" . (($current === $room['id']) ? ' selected' : '') . ">" . h($room['room_name']) . "</option>";
    }
    echo (isset($area) ? '</optgroup>' : '') . "</select></td>";
    $hint = '';
    if (!empty($r['candidates']))
    {
      $names = array();
      foreach ($r['candidates'] as $cid)
      {
        $names[] = $rooms[$cid]['room_name'] . ' (' . $rooms[$cid]['area_name'] . ')';
      }
      $hint = '<br><span class="orario-muted">' . (($r['method'] === 'ambigua') ? 'Possibili: ' : 'Forse: ') . h(implode(', ', $names)) . '</span>';
    }
    echo "<td><span class=\"orario-$cls\">" . h($label) . "</span>$hint</td></tr>\n";
    $i++;
  }
  echo "</tbody></table>\n";
  $label = $step ? "Salva e continua con l'anteprima delle lezioni" : "Salva le associazioni e rifai l'anteprima";
  echo "<p><input type=\"submit\" class=\"submit\" value=\"$label\"> ";
  echo "<input type=\"submit\" name=\"ignora_tutte\" value=\"Ignora tutte le aule non trovate\" " .
       "title=\"Le aule ancora su '— automatica / non trovata —' vengono segnate come non gestite in MRBS\"></p>\n";
  echo "</form>" . ($step ? "</div>" : "</details>") . "\n";
}


function orario_render_plan(array $plan, array $rooms, string $token, bool $with_confirm) : void
{
  $c = $plan['counts'];
  $opt = $plan['options'];

  echo "<h3>Anteprima</h3>\n";
  echo "<p>Periodo: dal " . h(orario_fmt_date($plan['window'][0])) . " (ore " . h(orario_fmt_time($plan['window'][0])) . ") al " .
       h(orario_fmt_date($plan['window'][1] - 1)) . ". ";
  if (!empty($plan['calendar_names']))
  {
    echo "Calendario: <b>" . h(implode(', ', array_unique($plan['calendar_names']))) . "</b>. ";
  }
  echo "Eventi nel file: <b>" . (int)$plan['n_events'] . "</b>.</p>\n";

  if (!empty($plan['file_blocking']))
  {
    echo "<div class=\"orario-box orario-box-error\"><b>Problemi bloccanti: non e' possibile importare questo file.</b><ul>";
    foreach ($plan['file_blocking'] as $msg)
    {
      echo "<li>" . h($msg) . "</li>";
    }
    echo "</ul></div>\n";
  }
  if (!empty($plan['file_problems']))
  {
    echo "<div class=\"orario-box orario-box-warning\"><b>Avvisi sul file</b><ul>";
    foreach ($plan['file_problems'] as $msg)
    {
      echo "<li>" . h($msg) . "</li>";
    }
    echo "</ul></div>\n";
  }

  echo "<table class=\"orario-summary\">\n";
  echo "<tr><td>Lezioni da <b>creare</b></td><td class=\"orario-num\">" . $c['create'] . "</td></tr>\n";
  echo "<tr><td>Lezioni gia' presenti e <b>invariate</b> (non vengono toccate)</td><td class=\"orario-num\">" . $c['invariata'] . "</td></tr>\n";
  echo "<tr><td>Lezioni importate in precedenza da <b>eliminare</b> (non piu' nel file)</td><td class=\"orario-num\">" . $c['delete'] . "</td></tr>\n";
  echo "<tr class=\"" . ($c['errore'] ? 'orario-row-error' : '') . "\"><td>Lezioni con <b>errori</b> (NON verranno importate)</td><td class=\"orario-num\">" . $c['errore'] . "</td></tr>\n";
  if ($c['duplicato'] || $c['unito'])
  {
    echo "<tr><td>Duplicati ignorati / lezioni unite in compresenza</td><td class=\"orario-num\">" . $c['duplicato'] . " / " . $c['unito'] . "</td></tr>\n";
  }
  foreach ($plan['excluded'] as $reason => $n)
  {
    echo "<tr class=\"orario-muted\"><td>Escluse: " . h($reason) . "</td><td class=\"orario-num\">$n</td></tr>\n";
  }
  echo "</table>\n";

  // Riepilogo per aula
  if (!empty($plan['rooms']))
  {
    echo "<details" . ((count($plan['rooms']) <= 15) ? ' open' : '') . "><summary>Riepilogo per aula (" . count($plan['rooms']) . " aule)</summary>\n";
    echo "<table class=\"orario-table\"><thead><tr><th>Aula</th><th>Da creare</th><th>Invariate</th><th>Da eliminare</th><th>Con errori</th></tr></thead><tbody>\n";
    $room_ids = array_keys($plan['rooms']);
    usort($room_ids, function($a, $b) use ($rooms) {
      return strnatcasecmp(($rooms[$a]['area_name'] ?? '') . ($rooms[$a]['room_name'] ?? ''), ($rooms[$b]['area_name'] ?? '') . ($rooms[$b]['room_name'] ?? ''));
    });
    foreach ($room_ids as $rid)
    {
      $rc = $plan['rooms'][$rid];
      echo "<tr><td>" . orario_room_label($rooms, $rid) . "</td><td class=\"orario-num\">" . $rc['create'] . "</td><td class=\"orario-num\">" . $rc['invariata'] .
           "</td><td class=\"orario-num\">" . $rc['delete'] . "</td><td class=\"orario-num" . ($rc['errore'] ? ' orario-error' : '') . "\">" . $rc['errore'] . "</td></tr>\n";
    }
    echo "</tbody></table></details>\n";
  }

  orario_render_mapping($plan, $rooms, $token);

  $errors = array();
  $warnings = array();
  $creates = array();
  foreach ($plan['occurrences'] as $occ)
  {
    if ($occ['status'] === 'errore')
    {
      $errors[] = $occ;
    }
    elseif (in_array($occ['status'], array('create', 'invariata'), true))
    {
      foreach ($occ['problems'] as $p)
      {
        if ($p['level'] === ORARIO_WARNING)
        {
          $warnings[] = $occ;
          break;
        }
      }
      if ($occ['status'] === 'create')
      {
        $creates[] = $occ;
      }
    }
  }

  echo "<h4>Lezioni con errori (" . count($errors) . ")</h4>\n";
  orario_render_occ_table($errors, $rooms, "Nessun errore.");

  echo "<details" . ((count($warnings) && count($warnings) <= 50) ? ' open' : '') . "><summary>Lezioni con avvisi, che verranno comunque importate (" . count($warnings) . ")</summary>\n";
  orario_render_occ_table($warnings, $rooms, "Nessun avviso.");
  echo "</details>\n";

  echo "<details><summary>Lezioni da eliminare (" . count($plan['to_delete']) . ")</summary>\n";
  if (empty($plan['to_delete']))
  {
    echo "<p class=\"orario-muted\">Nessuna.</p>\n";
  }
  else
  {
    echo "<table class=\"orario-table\"><thead><tr><th>Giorno e ora</th><th>Aula</th><th>Lezione</th><th>Note</th></tr></thead><tbody>\n";
    $n = 0;
    foreach ($plan['to_delete'] as $row)
    {
      if (++$n > ORARIO_MAX_ROWS)
      {
        echo "<tr><td colspan=\"4\" class=\"orario-muted\">... altre righe nel report CSV.</td></tr>\n";
        break;
      }
      echo "<tr><td class=\"orario-nowrap\">" . h(orario_fmt_interval($row['start_time'], $row['end_time'])) . "</td><td>" . orario_room_label($rooms, $row['room_id']) .
           "</td><td><a href=\"" . h(multisite('view_entry.php?id=' . $row['id'])) . "\" target=\"_blank\">" . h($row['name']) . "</a></td><td>" .
           (($row['warning'] !== '') ? '<div class="orario-avviso">' . h($row['warning']) . '</div>' : '') . "</td></tr>\n";
    }
    echo "</tbody></table>\n";
  }
  echo "</details>\n";

  echo "<details><summary>Lezioni da creare (" . count($creates) . ")</summary>\n";
  orario_render_occ_table($creates, $rooms, "Nessuna.");
  echo "</details>\n";

  // Report CSV
  echo "<form method=\"post\" action=\"" . h(multisite(this_page())) . "\" class=\"orario-inline\">";
  echo Form::getTokenHTML();
  echo "<input type=\"hidden\" name=\"action\" value=\"report\"><input type=\"hidden\" name=\"token\" value=\"" . h($token) . "\">";
  echo "<input type=\"submit\" value=\"Scarica il report completo (CSV per Excel)\"></form>\n";

  if (!$with_confirm)
  {
    return;
  }

  echo "<h3>Conferma</h3>\n";
  if (!empty($plan['file_blocking']))
  {
    echo "<p>Correggi i problemi bloccanti e ricarica il file.</p>\n";
    return;
  }
  if (($c['create'] == 0) && ($c['delete'] == 0))
  {
    echo "<p><b>Non c'e' nulla da modificare</b>: le prenotazioni in MRBS sono gia' allineate al file.</p>\n";
    return;
  }

  echo "<form method=\"post\" action=\"" . h(multisite(this_page())) . "\" class=\"orario-form\">\n";
  echo Form::getTokenHTML() . "\n";
  echo "<input type=\"hidden\" name=\"action\" value=\"conferma\">\n";
  echo "<input type=\"hidden\" name=\"token\" value=\"" . h($token) . "\">\n";
  echo "<input type=\"hidden\" name=\"fingerprint\" value=\"" . h($plan['fingerprint']) . "\">\n";
  echo orario_hidden_options($opt);
  echo "<p>Verranno create <b>" . $c['create'] . "</b> lezioni ed eliminate <b>" . $c['delete'] . "</b> lezioni importate in precedenza.</p>\n";
  if ($c['errore'] > 0)
  {
    echo "<p><label><input type=\"radio\" name=\"mode\" value=\"valide\" checked> Importa le lezioni corrette e <b>salta le " . $c['errore'] . " con errori</b> (restano nel report)</label><br>\n";
    echo "<label><input type=\"radio\" name=\"mode\" value=\"tutto\"> Importa solo se non ci sono errori (ora non procederebbe)</label></p>\n";
  }
  else
  {
    echo "<input type=\"hidden\" name=\"mode\" value=\"tutto\">\n";
  }
  echo "<p><label><input type=\"checkbox\" name=\"checked\" value=\"1\" required> Ho controllato l'anteprima</label></p>\n";
  echo "<p><input type=\"submit\" class=\"submit\" value=\"Conferma e importa\"> ";
  echo "<span class=\"orario-muted\">Tutte le modifiche vengono eseguite insieme: se qualcosa va storto non viene modificato nulla.</span></p>\n";
  echo "</form>\n";
}


// ---------------------------------------------------------------------------

$action = get_form_var('action', 'string', '');

if ($action !== '')
{
  Form::checkToken();
}

checkAuthorised(this_page());
if (!is_admin())
{
  showAccessDenied($view, $view_all, $year, $month, $day, $area, $room ?? null);
  exit;
}

// Download del report: va inviato prima dell'intestazione HTML
if ($action === 'report')
{
  $token = get_form_var('token', 'string', '');
  $path = orario_valid_token($token) ? orario_report_path($token) : null;
  if (isset($path) && is_readable($path))
  {
    header('Content-Type: text/csv; charset=utf-8');
    header('Content-Disposition: attachment; filename="report_import_orario_' . date('Ymd_His') . '.csv"');
    header('Content-Length: ' . filesize($path));
    readfile($path);
    exit;
  }
  $action = '';
  $report_missing = true;
}

$context = array(
  'view'      => $view,
  'view_all'  => $view_all,
  'year'      => $year,
  'month'     => $month,
  'day'       => $day,
  'area'      => $area,
  'room'      => $room ?? null
);

print_header($context);

?>
<style>
  .orario-wrap { max-width: 75em; }
  .orario-form fieldset { border: 1px solid #ccc; padding: 0.5em 1em; margin-bottom: 1em; }
  .orario-form legend { font-weight: bold; }
  .orario-muted { color: #666; font-size: 0.9em; }
  .orario-box { padding: 0.6em 1em; margin: 1em 0; border-radius: 4px; }
  .orario-box-error { background: #fde8e8; border: 1px solid #e0a0a0; }
  .orario-box-warning { background: #fff6dd; border: 1px solid #e6cf85; }
  .orario-box-ok { background: #e7f6e7; border: 1px solid #9fd09f; }
  .orario-table { border-collapse: collapse; margin: 0.5em 0 1em 0; }
  .orario-table th, .orario-table td { border: 1px solid #ddd; padding: 0.25em 0.5em; vertical-align: top; text-align: left; }
  .orario-table th { background: #f2f2f2; }
  .orario-summary td { padding: 0.15em 0.8em 0.15em 0; }
  .orario-num { text-align: right; font-weight: bold; }
  .orario-errore, .orario-error { color: #b00020; }
  .orario-avviso { color: #8a5a00; }
  .orario-info { color: #555; }
  .orario-ok { color: #1a7f37; }
  .orario-row-error td { color: #b00020; }
  .orario-nowrap { white-space: nowrap; }
  .orario-inline { display: inline-block; margin: 0.5em 0; }
  .orario-wrap select { max-width: 22em; }
  .orario-wrap label::after { content: none !important; }
  details { margin: 0.5em 0; }
  details summary { cursor: pointer; font-weight: bold; }
</style>
<?php

echo "<div class=\"orario-wrap\">\n";
echo "<h2>Importa orario delle aule</h2>\n";

$rooms = orario_get_rooms();

try
{
  if (($action === 'analizza') || ($action === 'associa'))
  {
    @set_time_limit(0);
    $opt = orario_get_options_from_form();
    $notes = array();
    if ($action === 'associa')
    {
      // Salva le associazioni scelte e rifa' l'analisi dello stesso file
      $token = get_form_var('token', 'string', '');
      $path = orario_source_path($token);
      if (!isset($path))
      {
        throw new \Exception("Il file caricato non e' piu' disponibile (sessione scaduta): caricalo di nuovo.");
      }
      $ignore_all = (get_form_var('ignora_tutte', 'string', '') !== '');
      $keys = get_form_var('map_key', 'array', array());
      $values = get_form_var('map_room', 'array', array());
      $map = orario_get_saved_map();
      $changed = 0;
      foreach ($keys as $i => $key)
      {
        $key = orario_normalize((string)$key);
        $val = (int)($values[$i] ?? 0);
        if ($ignore_all && ($val === 0))
        {
          $val = -1;
        }
        if ($key === '' || ($val > 0 && !isset($rooms[$val])))
        {
          continue;
        }
        $old = $map[$key] ?? 0;
        if ($val === 0)
        {
          unset($map[$key]);
        }
        else
        {
          $map[$key] = $val;
        }
        if ($old !== $val)
        {
          $changed++;
        }
      }
      orario_save_map($map);
      $notes[] = "Associazioni aule salvate ($changed modificate).";
    }
    else
    {
      $token = orario_read_input($notes);
      $path = orario_source_path($token);
    }
    $closure_errors = array();
    orario_parse_closures($opt['chiusure'], $closure_errors);
    if (empty($closure_errors))
    {
      orario_var_set('orario_chiusure', $opt['chiusure']);
    }
    $plan = orario_analyse($path, $opt);
    $plan['file_problems'] = array_merge($notes, $plan['file_problems']);
    orario_write_report($plan, $rooms, orario_report_path($token));
    if (($action === 'analizza') && orario_needs_room_step($plan))
    {
      if (!empty($notes))
      {
        echo "<p class=\"orario-muted\">" . h(implode(' ', $notes)) . "</p>\n";
      }
      orario_render_mapping($plan, $rooms, $token, true);
    }
    else
    {
      if ($action === 'associa')
      {
        echo "<h3>Passo 2 di 2</h3>\n";
      }
      orario_render_plan($plan, $rooms, $token, true);
    }
    echo "<p><a href=\"" . h(multisite(this_page())) . "\">&laquo; Ricomincia con un altro file o altre opzioni</a></p>\n";
  }

  elseif ($action === 'conferma')
  {
    $token = get_form_var('token', 'string', '');
    $path = orario_source_path($token);
    if (!isset($path))
    {
      throw new \Exception("Il file caricato non e' piu' disponibile (sessione scaduta): caricalo di nuovo.");
    }
    $opt = orario_get_options_from_form();
    $mode = (get_form_var('mode', 'string', 'tutto') === 'valide') ? 'valide' : 'tutto';
    $result = orario_apply($path, $opt, (string) get_form_var('fingerprint', 'string', ''), $mode);

    if (isset($result['plan']))
    {
      orario_write_report($result['plan'], $rooms, orario_report_path($token), $result);
    }

    if ($result['ok'])
    {
      $plan = $result['plan'];
      echo "<div class=\"orario-box orario-box-ok\"><b>" . h($result['message']) . "</b><br>";
      echo "Lezioni create: <b>" . $result['created'] . "</b> &middot; eliminate: <b>" . $result['deleted'] . "</b> &middot; invariate: <b>" . $plan['counts']['invariata'] . "</b>";
      if ($plan['counts']['errore'] > 0)
      {
        echo " &middot; <span class=\"orario-error\">non importate per errori: <b>" . $plan['counts']['errore'] . "</b></span>";
      }
      echo "</div>\n";
      echo "<form method=\"post\" action=\"" . h(multisite(this_page())) . "\" class=\"orario-inline\">";
      echo Form::getTokenHTML();
      echo "<input type=\"hidden\" name=\"action\" value=\"report\"><input type=\"hidden\" name=\"token\" value=\"" . h($token) . "\">";
      echo "<input type=\"submit\" value=\"Scarica il report di quanto fatto (CSV)\"></form>\n";
      if ($plan['counts']['errore'] > 0)
      {
        $errors = array_values(array_filter($plan['occurrences'], function($o) { return $o['status'] === 'errore'; }));
        echo "<h4>Lezioni non importate (" . count($errors) . ")</h4>\n";
        orario_render_occ_table($errors, $rooms, '');
      }
      echo "<p><a href=\"" . h(multisite(this_page())) . "\">Importa un altro file</a></p>\n";
    }
    else
    {
      echo "<div class=\"orario-box orario-box-error\"><b>Nessuna modifica effettuata.</b><br>" . h($result['message']) . "</div>\n";
      if (isset($result['plan']))
      {
        orario_render_plan($result['plan'], $rooms, $token, true);
      }
      echo "<p><a href=\"" . h(multisite(this_page())) . "\">&laquo; Ricomincia</a></p>\n";
    }
  }

  else
  {
    if (!empty($report_missing))
    {
      echo "<div class=\"orario-box orario-box-warning\">Il report non e' piu' disponibile: ripeti l'analisi.</div>\n";
    }
    echo "<p>Questa pagina importa l'orario scolastico da un file iCalendar (.ics). Prima viene mostrata un'<b>anteprima</b> " .
         "con tutte le lezioni, i conflitti con le prenotazioni esistenti e gli eventuali errori; il database viene modificato " .
         "solo dopo la tua conferma, tutto in una volta.</p>\n";
    echo "<p>Se reimporti un orario aggiornato, vengono create solo le lezioni nuove o cambiate e rimosse quelle che non ci sono piu'; " .
         "le lezioni uguali restano invariate e le prenotazioni fatte a mano non vengono mai cancellate.</p>\n";
    echo "<p>Per togliere le lezioni di una mattina di assemblea usa la pagina <a href=\"" . h(multisite('sospensioni_orario.php')) . "\">" .
         "<b>Sospensione lezioni</b></a>.</p>\n";
    orario_render_form(orario_default_options(), $rooms);
  }
}
catch (\Throwable $e)
{
  echo "<div class=\"orario-box orario-box-error\"><b>Errore:</b> " . h($e->getMessage()) . "</div>\n";
  if (!($e instanceof \Exception) || (get_class($e) !== 'Exception'))
  {
    trigger_error((string)$e, E_USER_WARNING);
  }
  echo "<p><a href=\"" . h(multisite(this_page())) . "\">&laquo; Torna indietro</a></p>\n";
}

echo "</div>\n";

print_footer();
