<?php
declare(strict_types=1);
namespace MRBS;

/*
 * Sospensione delle lezioni (es. assemblee degli studenti).
 * Elimina le prenotazioni create dall'import dell'orario che cadono interamente nella fascia
 * scelta e memorizza la sospensione, cosi' un nuovo import dell'orario non le ricrea.
 * Le prenotazioni fatte a mano non vengono mai toccate.
 */

use MRBS\Form\Form;

require "defaultincludes.inc";
require_once "mrbs_sql.inc";
require_once "functions_import_orario.inc";


function hs($s) : string
{
  return htmlspecialchars((string)$s, ENT_QUOTES, 'UTF-8');
}


function sosp_areas() : array
{
  $areas = array();
  foreach (orario_get_rooms() as $room)
  {
    if (empty($room['area_disabled']))
    {
      $areas[$room['area_id']] = $room['area_name'];
    }
  }
  return $areas;
}


function sosp_describe(array $susp, array $areas) : string
{
  $days = array('domenica', 'lunedi\'', 'martedi\'', 'mercoledi\'', 'giovedi\'', 'venerdi\'', 'sabato');
  $ts = strtotime($susp['date'] . ' 12:00');
  $text = $days[(int)date('w', $ts)] . ' ' . date('d/m/Y', $ts) . ', ' . $susp['from'] . '–' . $susp['to'];
  if (!empty($susp['areas']))
  {
    $names = array();
    foreach ($susp['areas'] as $a)
    {
      $names[] = $areas[$a] ?? "area $a";
    }
    $text .= ' (solo ' . implode(', ', $names) . ')';
  }
  if ($susp['reason'] !== '')
  {
    $text .= ' – ' . $susp['reason'];
  }
  return $text;
}


function sosp_hidden(array $susp) : string
{
  $html = '<input type="hidden" name="date" value="' . hs($susp['date']) . '">' .
          '<input type="hidden" name="from" value="' . hs($susp['from']) . '">' .
          '<input type="hidden" name="to" value="' . hs($susp['to']) . '">' .
          '<input type="hidden" name="reason" value="' . hs($susp['reason']) . '">';
  foreach ($susp['areas'] as $a)
  {
    $html .= '<input type="hidden" name="areas[]" value="' . (int)$a . '">';
  }
  return $html . "\n";
}


function sosp_table(array $rows, bool $show_owner = false) : void
{
  echo "<table class=\"orario-table\"><thead><tr><th>Orario</th><th>Aula</th><th>Prenotazione</th>" .
       ($show_owner ? "<th>Creata da</th>" : '') . "</tr></thead><tbody>\n";
  foreach ($rows as $row)
  {
    echo "<tr><td class=\"orario-nowrap\">" . hs(date('H:i', $row['start_time']) . '–' . date('H:i', $row['end_time'])) . "</td>" .
         "<td>" . hs($row['room_name']) . " <span class=\"orario-muted\">(" . hs($row['area_name']) . ")</span></td>" .
         "<td><a href=\"" . hs(multisite('view_entry.php?id=' . $row['id'])) . "\" target=\"_blank\">" . hs($row['name']) . "</a></td>" .
         ($show_owner ? "<td>" . hs($row['create_by']) . "</td>" : '') . "</tr>\n";
  }
  echo "</tbody></table>\n";
}


function sosp_form(array $areas, array $susp) : void
{
  echo "<form method=\"post\" action=\"" . hs(multisite(this_page())) . "\" class=\"orario-form\">\n";
  echo Form::getTokenHTML() . "\n";
  echo "<input type=\"hidden\" name=\"action\" value=\"anteprima\">\n";
  echo "<fieldset><legend>Nuova sospensione</legend>\n";
  echo "<p>Giorno <input type=\"date\" name=\"date\" value=\"" . hs($susp['date']) . "\" min=\"" . date('Y-m-d') . "\" required> ";
  echo "dalle <input type=\"time\" name=\"from\" value=\"" . hs($susp['from']) . "\" required> ";
  echo "alle <input type=\"time\" name=\"to\" value=\"" . hs($susp['to']) . "\" required></p>\n";
  echo "<p>Motivo <input type=\"text\" name=\"reason\" size=\"40\" maxlength=\"200\" value=\"" . hs($susp['reason']) . "\"></p>\n";
  echo "<p>Aree: <span class=\"orario-muted\">(nessuna selezionata = tutte)</span><br>\n";
  foreach ($areas as $id => $name)
  {
    $checked = in_array($id, $susp['areas'], true) ? ' checked' : '';
    echo "<label style=\"margin-right:1.5em\"><input type=\"checkbox\" name=\"areas[]\" value=\"$id\"$checked> " . hs($name) . "</label> ";
  }
  echo "</p>\n";
  echo "<p class=\"orario-muted\">Vengono eliminate solo le lezioni create dall'import dell'orario che stanno <b>interamente</b> " .
       "nella fascia indicata. Le prenotazioni fatte a mano e le lezioni che proseguono oltre la fascia non vengono toccate.</p>\n";
  echo "</fieldset>\n";
  echo "<p><input type=\"submit\" class=\"submit\" value=\"Mostra le lezioni che verrebbero eliminate\"></p>\n";
  echo "</form>\n";
}


function sosp_list(array $areas) : void
{
  $list = orario_get_suspensions();
  echo "<h3>Sospensioni registrate</h3>\n";
  if (empty($list))
  {
    echo "<p class=\"orario-muted\">Nessuna.</p>\n";
    return;
  }
  echo "<p class=\"orario-muted\">Un nuovo import dell'orario non ricrea le lezioni di queste fasce. Rimuovendo una sospensione " .
       "le lezioni NON vengono ripristinate subito: vengono ricreate al prossimo import dell'orario.</p>\n";
  echo "<table class=\"orario-table\"><tbody>\n";
  foreach ($list as $i => $susp)
  {
    $past = ($susp['date'] < date('Y-m-d'));
    echo "<tr" . ($past ? ' class="orario-muted"' : '') . "><td>" . hs(sosp_describe($susp, $areas)) . "</td><td>";
    echo "<form method=\"post\" action=\"" . hs(multisite(this_page())) . "\" class=\"orario-inline\" style=\"margin:0\">" .
         Form::getTokenHTML() . "<input type=\"hidden\" name=\"action\" value=\"rimuovi\">" .
         "<input type=\"hidden\" name=\"key\" value=\"" . hs(md5(json_encode($susp))) . "\">" .
         "<input type=\"submit\" value=\"Rimuovi\"></form></td></tr>\n";
  }
  echo "</tbody></table>\n";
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
  .orario-wrap label::after { content: none !important; }
  .orario-form fieldset { border: 1px solid #ccc; padding: 0.5em 1em; margin-bottom: 1em; }
  .orario-form legend { font-weight: bold; }
  .orario-muted { color: #666; font-size: 0.9em; }
  .orario-box { padding: 0.6em 1em; margin: 1em 0; border-radius: 4px; }
  .orario-box-error { background: #fde8e8; border: 1px solid #e0a0a0; }
  .orario-box-warning { background: #fff6dd; border: 1px solid #e6cf85; }
  .orario-box-ok { background: #e7f6e7; border: 1px solid #9fd09f; }
  .orario-table { border-collapse: collapse; margin: 0.5em 0 1em 0; }
  .orario-table th, .orario-table td { border: 1px solid #ddd; padding: 0.25em 0.5em; vertical-align: middle; text-align: left; }
  .orario-table th { background: #f2f2f2; }
  .orario-nowrap { white-space: nowrap; }
  .orario-inline { display: inline-block; }
  details { margin: 0.5em 0; }
  details summary { cursor: pointer; font-weight: bold; }
</style>
<?php

echo "<div class=\"orario-wrap\">\n";
echo "<h2>Sospensione lezioni (assemblee)</h2>\n";
echo "<p><a href=\"" . hs(multisite('import_orario.php')) . "\">&laquo; Importa orario delle aule</a></p>\n";

$areas = sosp_areas();
$default = array('date' => date('Y-m-d', strtotime('+1 day')), 'from' => '08:00', 'to' => '13:00', 'areas' => array(), 'reason' => 'Assemblea degli studenti');

try
{
  if (($action === 'anteprima') || ($action === 'conferma'))
  {
    $errors = array();
    $susp = orario_validate_suspension((string) get_form_var('date', 'string', ''), (string) get_form_var('from', 'string', ''),
                                       (string) get_form_var('to', 'string', ''), (array) get_form_var('areas', 'array', array()),
                                       (string) get_form_var('reason', 'string', ''), $errors);
    if (!empty($errors))
    {
      echo "<div class=\"orario-box orario-box-error\">" . hs(implode(' ', $errors)) . "</div>\n";
      sosp_form($areas, array_merge($default, array_filter($susp)));
    }
    else
    {
      $show_preview = true;
      if ($action === 'conferma')
      {
        $result = orario_apply_suspension($susp, (string) get_form_var('fingerprint', 'string', ''));
        if ($result['ok'])
        {
          $show_preview = false;
          echo "<div class=\"orario-box orario-box-ok\"><b>" . hs($result['message']) . "</b> " . hs(sosp_describe($susp, $areas)) .
               "<br>Lezioni eliminate: <b>" . $result['deleted'] . "</b>. Un nuovo import dell'orario non le ricreera'.</div>\n";
          sosp_list($areas);
          echo "<p><a href=\"" . hs(multisite(this_page())) . "\">Registra un'altra sospensione</a></p>\n";
        }
        else
        {
          echo "<div class=\"orario-box orario-box-error\"><b>Nessuna modifica effettuata.</b> " . hs($result['message']) . "</div>\n";
        }
      }

      if ($show_preview)
      {
        $c = orario_suspension_candidates($susp);
        echo "<h3>Anteprima: " . hs(sosp_describe($susp, $areas)) . "</h3>\n";
        echo "<p>Lezioni dell'orario da eliminare: <b>" . count($c['delete']) . "</b>";
        if (!empty($c['partial']))
        {
          echo " &middot; lezioni a cavallo della fascia (non eliminate): <b>" . count($c['partial']) . "</b>";
        }
        if (!empty($c['manual']))
        {
          echo " &middot; prenotazioni fatte a mano (non eliminate): <b>" . count($c['manual']) . "</b>";
        }
        echo "</p>\n";

        if (!empty($c['delete']))
        {
          echo "<details" . ((count($c['delete']) <= 60) ? ' open' : '') . "><summary>Lezioni che verranno eliminate (" . count($c['delete']) . ")</summary>\n";
          sosp_table($c['delete']);
          echo "</details>\n";
        }
        if (!empty($c['partial']))
        {
          echo "<div class=\"orario-box orario-box-warning\"><b>Lezioni a cavallo della fascia: NON vengono eliminate.</b> " .
               "Iniziano prima o finiscono dopo la fascia indicata; se vanno tolte, modificale o cancellale a mano.</div>\n";
          sosp_table($c['partial']);
        }
        if (!empty($c['manual']))
        {
          echo "<details><summary>Prenotazioni fatte a mano nella fascia: NON vengono eliminate (" . count($c['manual']) . ")</summary>\n";
          sosp_table($c['manual'], true);
          echo "</details>\n";
        }

        echo "<form method=\"post\" action=\"" . hs(multisite(this_page())) . "\" class=\"orario-form\">\n";
        echo Form::getTokenHTML() . "\n";
        echo "<input type=\"hidden\" name=\"action\" value=\"conferma\">\n";
        echo "<input type=\"hidden\" name=\"fingerprint\" value=\"" . hs(orario_suspension_fingerprint($susp, $c)) . "\">\n";
        echo sosp_hidden($susp);
        $label = empty($c['delete']) ? "Registra la sospensione (nessuna lezione da eliminare)"
                                     : "Elimina " . count($c['delete']) . " lezioni e registra la sospensione";
        echo "<p><label><input type=\"checkbox\" name=\"checked\" value=\"1\" required> Ho controllato l'elenco</label></p>\n";
        echo "<p><input type=\"submit\" class=\"submit\" value=\"" . hs($label) . "\"> ";
        echo "<a href=\"" . hs(multisite(this_page())) . "\">Annulla</a></p>\n";
        echo "</form>\n";
      }
    }
  }

  elseif ($action === 'rimuovi')
  {
    $key = (string) get_form_var('key', 'string', '');
    $list = orario_get_suspensions();
    $new = array_filter($list, function($x) use ($key) { return md5(json_encode($x)) !== $key; });
    if (count($new) < count($list))
    {
      orario_save_suspensions($new);
      echo "<div class=\"orario-box orario-box-ok\">Sospensione rimossa. Le lezioni di quella fascia verranno ricreate al prossimo import dell'orario.</div>\n";
    }
    sosp_form($areas, $default);
    sosp_list($areas);
  }

  else
  {
    sosp_form($areas, $default);
    sosp_list($areas);
  }
}
catch (\Throwable $e)
{
  echo "<div class=\"orario-box orario-box-error\"><b>Errore:</b> " . hs($e->getMessage()) . "</div>\n";
  echo "<p><a href=\"" . hs(multisite(this_page())) . "\">&laquo; Torna indietro</a></p>\n";
}

echo "</div>\n";
print_footer();
