<?php
declare(strict_types=1);
namespace MRBS;

/*
 * Import controllato dell'orario scolastico (file iCalendar .ics, ad es. esportati
 * da Index Education / EDT) in MRBS.
 *
 * Il flusso e' in due fasi:
 *   1. orario_analyse()  - legge il file, calcola TUTTE le lezioni, esegue tutti i
 *                          controlli e confronta con le prenotazioni gia' presenti.
 *                          NON scrive nulla nel database.
 *   2. orario_apply()    - ricalcola il piano dentro una transazione, verifica che
 *                          sia identico a quello mostrato in anteprima e solo allora
 *                          elimina le lezioni obsolete e crea quelle nuove.  In caso di
 *                          qualunque errore viene fatto il rollback completo.
 *
 * Impostazioni opzionali (da copiare in config.inc.php se si vogliono cambiare):
 *
 *   $orario_uid_marker = 'Index-Education';   // testo presente nell'UID delle lezioni importate
 *   $orario_room_aliases = array(              // nome nel file => "Area/Aula" oppure id numerico
 *     'LAB. INFO 1' => 'Sede/Lab Informatica 1',
 *     'PALESTRA'    => 12,
 *   );
 *   $orario_fine_lezioni = '06-04';            // giorno-mese proposto come fine periodo
 *   $orario_shift_warning_minutes = 15;        // avvisa se l'arrotondamento sposta di piu'
 *   $orario_max_duration_hours = 8;            // avvisa per lezioni piu' lunghe
 *   $orario_tmp_dir = null;                    // cartella file temporanei (default: temp di sistema)
 */

use DateTimeImmutable;
use DateTimeZone;
use DateInterval;
use Exception;

const ORARIO_ERROR   = 'errore';
const ORARIO_WARNING = 'avviso';
const ORARIO_INFO    = 'info';


function orario_setting(string $name, $default)
{
  return (isset($GLOBALS[$name])) ? $GLOBALS[$name] : $default;
}


function orario_uid_marker() : string
{
  return (string) orario_setting('orario_uid_marker', 'Index-Education');
}


function orario_tmp_dir() : string
{
  $dir = orario_setting('orario_tmp_dir', null);
  if (!isset($dir) || ($dir === ''))
  {
    $dir = sys_get_temp_dir();
  }
  return rtrim($dir, '/\\');
}


// Proposta per la data di fine periodo: il prossimo "fine lezioni" (default 4 giugno)
function orario_default_end_date() : string
{
  $md = (string) orario_setting('orario_fine_lezioni', '06-04');
  if (!preg_match('/^(\d{2})-(\d{2})$/', $md))
  {
    $md = '06-04';
  }
  $year = (int) date('Y');
  $candidate = "$year-$md";
  if ($candidate < date('Y-m-d'))
  {
    $candidate = ($year + 1) . "-$md";
  }
  return $candidate;
}


/* ---------------------------------------------------------------------------
 * File temporanei (il file caricato viene conservato tra anteprima e conferma)
 * ------------------------------------------------------------------------- */

function orario_valid_token(?string $token) : bool
{
  return isset($token) && (preg_match('/^[a-f0-9]{32}$/', $token) === 1);
}


// Percorso del file .ics salvato (null se il token non e' valido o il file non c'e' piu')
function orario_source_path(?string $token) : ?string
{
  if (!orario_valid_token($token))
  {
    return null;
  }
  $path = orario_tmp_dir() . "/mrbs_orario_$token.ics";
  return is_readable($path) ? $path : null;
}


function orario_report_path(string $token) : string
{
  return orario_tmp_dir() . "/mrbs_orario_$token.csv";
}


// Elimina i file temporanei piu' vecchi di 2 giorni
function orario_cleanup_tmp() : void
{
  $files = glob(orario_tmp_dir() . '/mrbs_orario_*');
  if ($files === false)
  {
    return;
  }
  foreach ($files as $file)
  {
    if (is_file($file) && (filemtime($file) < time() - 2*86400))
    {
      @unlink($file);
    }
  }
}


/* ---------------------------------------------------------------------------
 * Lettura del file
 * ------------------------------------------------------------------------- */

/*
 * Salva il file caricato (ics, zip con piu' ics, gzip) come unico file iCalendar UTF-8
 * nella cartella temporanea, un calendario alla volta per non occupare memoria.
 * Restituisce il token che identifica il file.  Gli avvisi vanno in $notes.
 */
function orario_store_upload(string &$raw, string $filename, array &$notes) : string
{
  orario_cleanup_tmp();
  $token = bin2hex(random_bytes(16));
  $path = orario_tmp_dir() . "/mrbs_orario_$token.ics";
  $out = @fopen($path, 'wb');
  if ($out === false)
  {
    throw new Exception("Impossibile salvare il file temporaneo in " . orario_tmp_dir());
  }

  try
  {
    // ZIP: copia uno dopo l'altro tutti i file .ics contenuti
    if (str_starts_with($raw, "PK\x03\x04"))
    {
      if (!class_exists('ZipArchive'))
      {
        throw new Exception("Il server non supporta i file ZIP: carica direttamente i file .ics.");
      }
      $tmp = tempnam(orario_tmp_dir(), 'mrbs_orario_zip');
      file_put_contents($tmp, $raw);
      $raw = '';   // libera la memoria
      $zip = new \ZipArchive();
      if ($zip->open($tmp) !== true)
      {
        @unlink($tmp);
        throw new Exception("Il file ZIP non e' leggibile.");
      }
      $n = 0;
      for ($i=0; $i<$zip->numFiles; $i++)
      {
        $name = $zip->getNameIndex($i);
        if (preg_match('/\.(ics|ical|ifb|icalendar)$/i', $name) && !str_contains($name, '__MACOSX'))
        {
          $content = $zip->getFromIndex($i);
          if ($content !== false)
          {
            fwrite($out, orario_to_utf8($content, $name, $notes) . "\r\n");
            $n++;
          }
          unset($content);
        }
      }
      $zip->close();
      @unlink($tmp);
      if ($n == 0)
      {
        throw new Exception("Lo ZIP non contiene file .ics.");
      }
      $notes[] = "$n file .ics trovati nello ZIP.";
    }
    else
    {
      // GZIP
      if (str_starts_with($raw, "\x1f\x8b"))
      {
        $decoded = @gzdecode($raw);
        if ($decoded === false)
        {
          throw new Exception("Il file compresso non e' leggibile.");
        }
        $raw = $decoded;
        unset($decoded);
      }
      $text = orario_to_utf8($raw, $filename, $notes);
      $raw = '';
      if (stripos($text, 'BEGIN:VCALENDAR') === false)
      {
        throw new Exception("Il file non e' un calendario iCalendar (manca BEGIN:VCALENDAR).");
      }
      // File con soli CR come fine riga (raro)
      if ((strpos($text, "\n") === false) && (strpos($text, "\r") !== false))
      {
        $text = str_replace("\r", "\n", $text);
      }
      fwrite($out, $text);
      unset($text);
    }
    fclose($out);
  }
  catch (\Throwable $e)
  {
    fclose($out);
    @unlink($path);
    throw $e;
  }
  return $token;
}


function orario_to_utf8(string $content, string $name, array &$notes) : string
{
  // Toglie il BOM
  if (str_starts_with($content, "\xEF\xBB\xBF"))
  {
    $content = substr($content, 3);
  }
  if (!mb_check_encoding($content, 'UTF-8'))
  {
    $content = mb_convert_encoding($content, 'UTF-8', 'Windows-1252');
    $notes[] = "Il file '$name' non era in UTF-8: convertito da Windows-1252 (controlla le lettere accentate).";
  }
  return $content;
}


// Parser di una riga iCalendar (gia' "unfolded").  Restituisce null se non valida.
function orario_parse_line(string $line) : ?array
{
  $len = strlen($line);
  $in_quotes = false;
  $colon = null;
  for ($i=0; $i<$len; $i++)
  {
    $c = $line[$i];
    if ($c === '"')
    {
      $in_quotes = !$in_quotes;
    }
    elseif (($c === ':') && !$in_quotes)
    {
      $colon = $i;
      break;
    }
  }
  if (!isset($colon))
  {
    return null;
  }
  $head = substr($line, 0, $colon);
  $value = substr($line, $colon + 1);

  // Divide nome e parametri sui ';' fuori dalle virgolette
  $pieces = array();
  $current = '';
  $in_quotes = false;
  $hlen = strlen($head);
  for ($i=0; $i<$hlen; $i++)
  {
    $c = $head[$i];
    if ($c === '"')
    {
      $in_quotes = !$in_quotes;
      $current .= $c;
    }
    elseif (($c === ';') && !$in_quotes)
    {
      $pieces[] = $current;
      $current = '';
    }
    else
    {
      $current .= $c;
    }
  }
  $pieces[] = $current;

  $name = strtoupper(trim(array_shift($pieces)));
  if ($name === '')
  {
    return null;
  }
  $params = array();
  foreach ($pieces as $piece)
  {
    $kv = explode('=', $piece, 2);
    $pname = strtoupper(trim($kv[0]));
    $pvalue = trim($kv[1] ?? '');
    if ((strlen($pvalue) >= 2) && ($pvalue[0] === '"') && (substr($pvalue, -1) === '"'))
    {
      $pvalue = substr($pvalue, 1, -1);
    }
    $params[$pname] = $pvalue;
  }

  return array('name' => $name, 'params' => $params, 'value' => $value);
}


function orario_unescape_text(string $value) : string
{
  return strtr($value, array('\\n' => "\n", '\\N' => "\n", '\\,' => ',', '\\;' => ';', '\\\\' => '\\'));
}


// Proprieta' degli eventi che servono all'import (le altre, es. X-ALT-DESC, COLOR, vengono scartate
// subito per non occupare memoria con file di tutta la scuola).
const ORARIO_EVENT_PROPS = array('UID', 'DTSTART', 'DTEND', 'DURATION', 'SUMMARY', 'DESCRIPTION', 'LOCATION',
                                 'STATUS', 'CLASS', 'RRULE', 'EXDATE', 'RECURRENCE-ID');

/*
 * Legge i VEVENT dal file su disco riga per riga e li restituisce uno alla volta (generatore):
 * in memoria c'e' sempre un solo evento, qualunque sia la dimensione del file.
 * Ogni evento e' un array nome_proprieta => lista di proprieta', piu' '_line' e '_calname'.
 * Problemi del file e nomi dei calendari vengono aggiunti agli array passati per riferimento.
 */
function orario_iter_events(string $path, array &$file_problems, array &$calendar_names) : \Generator
{
  $fh = @fopen($path, 'rb');
  if ($fh === false)
  {
    throw new Exception("Impossibile leggere il file caricato.");
  }

  $stack = array();
  $current = null;
  $event_line = 0;
  $current_calname = '';
  $bad_lines = 0;
  $line_no = 0;
  $pending = null;
  $pending_line = 0;
  $seen_vcalendar = false;

  try
  {
    while (true)
    {
      $pl = fgets($fh);
      $eof = ($pl === false);
      if (!$eof)
      {
        $line_no++;
        $pl = rtrim($pl, "\r\n");
        // Unfolding (RFC 5545 3.1): le righe che iniziano con spazio continuano la precedente
        if (isset($pending) && ($pl !== '') && (($pl[0] === ' ') || ($pl[0] === "\t")))
        {
          $pending .= substr($pl, 1);
          continue;
        }
      }

      // Elabora la riga logica completa
      if (isset($pending) && (trim($pending) !== ''))
      {
        $line = $pending;
        $skip = false;
        // Scarta subito le proprieta' che non servono, prima ancora di analizzarle
        if (isset($current) && (end($stack) === 'VEVENT'))
        {
          $name = strtoupper((string) strtok($line, ';:'));
          if (($name !== 'BEGIN') && ($name !== 'END') && !in_array($name, ORARIO_EVENT_PROPS, true))
          {
            $skip = true;
          }
        }
        $prop = $skip ? null : orario_parse_line($line);
        if (!$skip && !isset($prop))
        {
          if (isset($current) && (++$bad_lines <= 20))
          {
            $file_problems[] = "Riga $pending_line non valida, ignorata: " . utf8_substr($line, 0, 80);
          }
        }
        elseif (!$skip)
        {
          if ($prop['name'] === 'BEGIN')
          {
            $component = strtoupper(trim($prop['value']));
            $stack[] = $component;
            if ($component === 'VCALENDAR')
            {
              $seen_vcalendar = true;
              $current_calname = '';   // ogni calendario (anche dentro uno ZIP) ha il suo nome
            }
            if (($component === 'VEVENT') && !isset($current))
            {
              $current = array();
              $event_line = $pending_line;
            }
          }
          elseif ($prop['name'] === 'END')
          {
            $component = strtoupper(trim($prop['value']));
            $top = array_pop($stack);
            if ($top !== $component)
            {
              $file_problems[] = "Riga $pending_line: END:$component non corrisponde a BEGIN:$top.";
            }
            if (($component === 'VEVENT') && isset($current) && !in_array('VEVENT', $stack, true))
            {
              $current['_line'] = $event_line;
              $current['_calname'] = $current_calname;
              $event = $current;
              $current = null;
              yield $event;
            }
          }
          elseif (!isset($current))
          {
            // Proprieta' del calendario (il nome del calendario dice di quale aula e' il file)
            if ($prop['name'] === 'X-WR-CALNAME')
            {
              $current_calname = trim(orario_unescape_text($prop['value']));
              $calendar_names[] = $current_calname;
            }
          }
          elseif (end($stack) === 'VEVENT')   // ignora i sotto-componenti (es. VALARM)
          {
            $current[$prop['name']][] = $prop;
          }
        }
      }

      if ($eof)
      {
        break;
      }
      $pending = $pl;
      $pending_line = $line_no;
    }
  }
  finally
  {
    fclose($fh);
  }

  if (!$seen_vcalendar)
  {
    throw new Exception("Il file non e' un calendario iCalendar (manca BEGIN:VCALENDAR).");
  }
  if ($bad_lines > 20)
  {
    $file_problems[] = "... e altre " . ($bad_lines - 20) . " righe non valide.";
  }
  if (isset($current))
  {
    $file_problems[] = "Il file termina senza chiudere l'ultimo evento (END:VEVENT mancante): file troncato?";
  }
}


/* ---------------------------------------------------------------------------
 * Date e orari
 * ------------------------------------------------------------------------- */

function orario_timezone(?string $tzid, array &$warnings) : DateTimeZone
{
  static $cache = array();
  $local = new DateTimeZone(date_default_timezone_get());

  if (!isset($tzid) || ($tzid === ''))
  {
    return $local;
  }
  if (isset($cache[$tzid]))
  {
    return $cache[$tzid];
  }

  $clean = ltrim($tzid, '/');
  try
  {
    $tz = new DateTimeZone($clean);
  }
  catch (Exception $e)
  {
    // Nomi di fuso orario Windows comuni per l'Italia
    $windows = array(
      'W. Europe Standard Time'       => 'Europe/Rome',
      'Romance Standard Time'         => 'Europe/Paris',
      'Central Europe Standard Time'  => 'Europe/Budapest',
      'Central European Standard Time'=> 'Europe/Warsaw',
      'GMT Standard Time'             => 'Europe/London',
    );
    if (isset($windows[$clean]))
    {
      $tz = new DateTimeZone($windows[$clean]);
    }
    else
    {
      $tz = $local;
      $warnings[] = "Fuso orario '$tzid' non riconosciuto: uso " . $local->getName() . ".";
    }
  }
  $cache[$tzid] = $tz;
  return $tz;
}


// Converte una data/ora iCalendar.  Restituisce array(DateTimeImmutable, is_date) o null.
function orario_parse_datetime(array $prop, array &$warnings) : ?array
{
  $value = trim($prop['value']);
  $params = $prop['params'];

  if ((($params['VALUE'] ?? '') === 'DATE') || preg_match('/^\d{8}$/', $value))
  {
    $tz = new DateTimeZone(date_default_timezone_get());
    $dt = DateTimeImmutable::createFromFormat('!Ymd', substr($value, 0, 8), $tz);
    return ($dt === false) ? null : array($dt, true);
  }

  if (!preg_match('/^(\d{8}T\d{6})(Z?)$/i', $value, $m))
  {
    return null;
  }

  if ($m[2] !== '')
  {
    $tz = new DateTimeZone('UTC');
  }
  else
  {
    // Con TZID uso quel fuso; senza TZID l'ora e' "floating" e la interpreto
    // nel fuso orario di MRBS (e non in UTC, come fa l'import standard).
    $tz = orario_timezone($params['TZID'] ?? null, $warnings);
  }

  $dt = DateTimeImmutable::createFromFormat('Ymd\THis', strtoupper($m[1]), $tz);
  if ($dt === false)
  {
    return null;
  }
  $errors = DateTimeImmutable::getLastErrors();
  if (($errors !== false) && ($errors['warning_count'] > 0))
  {
    return null;   // es. 20260231
  }
  // Riporta tutto al fuso di MRBS, mantenendo l'istante
  return array($dt->setTimezone(new DateTimeZone(date_default_timezone_get())), false);
}


function orario_parse_duration(string $value) : ?int
{
  $value = trim($value);
  if (!preg_match('/^\+?P(?:(\d+)W)?(?:(\d+)D)?(?:T(?:(\d+)H)?(?:(\d+)M)?(?:(\d+)S)?)?$/', $value, $m) || ($value === 'P'))
  {
    return null;
  }
  return ((int)($m[1] ?? 0)) * 7*86400 + ((int)($m[2] ?? 0)) * 86400 +
         ((int)($m[3] ?? 0)) * 3600 + ((int)($m[4] ?? 0)) * 60 + ((int)($m[5] ?? 0));
}


// Espande una RRULE (DAILY / WEEKLY, con INTERVAL, BYDAY, UNTIL, COUNT).
// Restituisce la lista di DateTimeImmutable di inizio, oppure una stringa di errore.
function orario_expand_rrule(string $rrule, DateTimeImmutable $dtstart, int $horizon, array &$warnings)
{
  $rules = array();
  foreach (explode(';', $rrule) as $part)
  {
    if ($part === '')
    {
      continue;
    }
    $kv = explode('=', $part, 2);
    $rules[strtoupper(trim($kv[0]))] = strtoupper(trim($kv[1] ?? ''));
  }

  $freq = $rules['FREQ'] ?? '';
  if (!in_array($freq, array('DAILY', 'WEEKLY'), true))
  {
    return "ripetizione '$freq' non supportata (sono gestite solo giornaliera e settimanale)";
  }
  $unsupported = array_diff(array_keys($rules), array('FREQ', 'INTERVAL', 'BYDAY', 'UNTIL', 'COUNT', 'WKST'));
  if (!empty($unsupported))
  {
    return "regola di ripetizione non supportata (" . implode(', ', $unsupported) . ")";
  }

  $interval = max(1, (int)($rules['INTERVAL'] ?? 1));
  $count = isset($rules['COUNT']) ? (int)$rules['COUNT'] : null;
  $until = PHP_INT_MAX;
  if (isset($rules['UNTIL']))
  {
    $u = orario_parse_datetime(array('value' => $rules['UNTIL'], 'params' => array()), $warnings);
    if (!isset($u))
    {
      return "data UNTIL non valida nella ripetizione";
    }
    // Una data senza ora include tutto il giorno
    $until = ($u[1]) ? $u[0]->modify('+1 day')->getTimestamp() - 1 : $u[0]->getTimestamp();
  }
  $limit = min($until, $horizon);

  $result = array();
  $safety = 0;

  if ($freq === 'DAILY')
  {
    $dt = $dtstart;
    while ($dt->getTimestamp() <= $limit)
    {
      if (isset($count) && (count($result) >= $count))
      {
        break;
      }
      $result[] = $dt;
      $dt = $dt->modify("+$interval day");
      if (++$safety > 10000)
      {
        return "ripetizione troppo lunga";
      }
    }
    return $result;
  }

  // WEEKLY
  $map = array('MO' => 1, 'TU' => 2, 'WE' => 3, 'TH' => 4, 'FR' => 5, 'SA' => 6, 'SU' => 7);
  $days = array();
  if (isset($rules['BYDAY']) && ($rules['BYDAY'] !== ''))
  {
    foreach (explode(',', $rules['BYDAY']) as $d)
    {
      $d = trim($d);
      if (!isset($map[$d]))
      {
        return "giorno '$d' non valido nella ripetizione";
      }
      $days[] = $map[$d];
    }
  }
  else
  {
    $days[] = (int) $dtstart->format('N');
  }
  $days = array_unique($days);
  sort($days);

  // Lunedi' della settimana di DTSTART, alla stessa ora
  $week_start = $dtstart->modify('-' . ((int)$dtstart->format('N') - 1) . ' day');
  $week = 0;
  while (true)
  {
    $base = $week_start->modify('+' . ($week * 7) . ' day');
    if ($base->getTimestamp() > $limit)
    {
      break;
    }
    foreach ($days as $dow)
    {
      $dt = $base->modify('+' . ($dow - 1) . ' day');
      if ($dt < $dtstart)
      {
        continue;
      }
      if ($dt->getTimestamp() > $limit)
      {
        break 2;
      }
      if (isset($count) && (count($result) >= $count))
      {
        break 2;
      }
      $result[] = $dt;
    }
    $week += $interval;
    if (++$safety > 5000)
    {
      return "ripetizione troppo lunga";
    }
  }
  return $result;
}


function orario_fmt_date(int $t) : string
{
  return date('d/m/Y', $t);
}

function orario_fmt_time(int $t) : string
{
  return date('H:i', $t);
}

function orario_fmt_interval(int $start, int $end) : string
{
  $days = array('dom', 'lun', 'mar', 'mer', 'gio', 'ven', 'sab');
  return $days[(int)date('w', $start)] . ' ' . orario_fmt_date($start) . ' ' .
         orario_fmt_time($start) . '–' . orario_fmt_time($end);
}


/* ---------------------------------------------------------------------------
 * Aule
 * ------------------------------------------------------------------------- */

function orario_normalize(string $s) : string
{
  $s = mb_strtolower(trim($s), 'UTF-8');
  if (function_exists('iconv'))
  {
    $t = @iconv('UTF-8', 'ASCII//TRANSLIT//IGNORE', $s);
    if (is_string($t) && ($t !== ''))
    {
      $s = $t;
    }
  }
  return preg_replace('/[^a-z0-9]/', '', $s);
}


function orario_get_rooms() : array
{
  $sql = "SELECT R.id, R.room_name, R.disabled AS room_disabled, R.area_id,
                 A.area_name, A.disabled AS area_disabled, A.sort_key AS area_sort_key
            FROM " . _tbl('room') . " R, " . _tbl('area') . " A
           WHERE R.area_id = A.id
        ORDER BY A.sort_key, A.area_name, R.sort_key, R.room_name";
  $res = db()->query($sql);
  $rooms = array();
  while (false !== ($row = $res->next_row_keyed()))
  {
    $row['id'] = (int) $row['id'];
    $row['area_id'] = (int) $row['area_id'];
    $rooms[$row['id']] = $row;
  }
  return $rooms;
}


// Normalizzazione "tollerante": ignora anche parole generiche come Lab, Laboratorio, Aula
function orario_normalize_relaxed(string $s) : string
{
  $s = mb_strtolower($s, 'UTF-8');
  $s = preg_replace('/\b(laboratorio|laborat|lab|aula|aule|room)\b\.?/u', ' ', $s);
  return orario_normalize($s);
}


/* Associazioni salvate dalla pagina (tabella variables di MRBS) */

function orario_var_get(string $name) : ?string
{
  $sql = "SELECT variable_content FROM " . _tbl('variables') . " WHERE variable_name=? LIMIT 1";
  $res = db()->query($sql, array($name));
  $row = $res->next_row_keyed();
  return ($row === false || !isset($row['variable_content'])) ? null : (string)$row['variable_content'];
}


function orario_var_set(string $name, string $content) : void
{
  $sql = "SELECT COUNT(*) FROM " . _tbl('variables') . " WHERE variable_name=?";
  if (db()->query1($sql, array($name)) > 0)
  {
    db()->command("UPDATE " . _tbl('variables') . " SET variable_content=? WHERE variable_name=?", array($content, $name));
  }
  else
  {
    db()->command("INSERT INTO " . _tbl('variables') . " (variable_name, variable_content) VALUES (?, ?)", array($name, $content));
  }
}


// Testo normalizzato => id aula (-1 = aula da ignorare, non gestita in MRBS)
function orario_get_saved_map() : array
{
  $json = orario_var_get('orario_room_map');
  $map = isset($json) ? json_decode($json, true) : null;
  return is_array($map) ? $map : array();
}


function orario_save_map(array $map) : void
{
  orario_var_set('orario_room_map', json_encode($map, JSON_UNESCAPED_UNICODE));
}


// Indice per riconoscere le aule dal testo del file
function orario_build_room_index(array $rooms) : array
{
  $index = array('by_name' => array(), 'by_full' => array(), 'relaxed' => array(), 'alias' => array(),
                 'saved' => orario_get_saved_map());
  foreach ($rooms as $room)
  {
    $index['by_name'][orario_normalize($room['room_name'])][] = $room['id'];
    $index['by_full'][orario_normalize($room['area_name'] . $room['room_name'])][] = $room['id'];
    $relaxed = orario_normalize_relaxed($room['room_name']);
    if ($relaxed !== '')
    {
      $index['relaxed'][$relaxed][] = $room['id'];
    }
  }
  $aliases = orario_setting('orario_room_aliases', array());
  if (is_array($aliases))
  {
    foreach ($aliases as $text => $target)
    {
      $id = null;
      if (is_int($target) || ctype_digit((string)$target))
      {
        $id = isset($rooms[(int)$target]) ? (int)$target : null;
      }
      else
      {
        $parts = preg_split('/\s*\/\s*/', (string)$target, 2);
        foreach ($rooms as $room)
        {
          if (count($parts) == 2)
          {
            if ((orario_normalize($room['area_name']) === orario_normalize($parts[0])) &&
                (orario_normalize($room['room_name']) === orario_normalize($parts[1])))
            {
              $id = $room['id'];
            }
          }
          elseif (orario_normalize($room['room_name']) === orario_normalize($parts[0]))
          {
            $id = $room['id'];
          }
        }
      }
      $index['alias'][orario_normalize((string)$text)] = $id;   // null = alias non valido
      if (!isset($id))
      {
        $index['bad_alias'][] = (string)$text;
      }
    }
  }
  return $index;
}


/*
 * Cerca l'aula MRBS che corrisponde a UN nome di aula del file.
 * Restituisce array('id' => int|null, 'method' => string, 'candidates' => [ids])
 *   method: associata (salvata dalla pagina), alias (config), esatto, simile,
 *           ignorata, ambigua, non trovata
 */
function orario_resolve_room(string $text, array $index, array $rooms) : array
{
  $key = orario_normalize($text);
  $result = array('id' => null, 'method' => 'non trovata', 'candidates' => array());
  if ($key === '')
  {
    return $result;
  }

  if (isset($index['saved'][$key]))
  {
    $id = (int)$index['saved'][$key];
    if ($id === -1)
    {
      return array('id' => null, 'method' => 'ignorata', 'candidates' => array());
    }
    if (isset($rooms[$id]))
    {
      return array('id' => $id, 'method' => 'associata', 'candidates' => array());
    }
  }
  if (array_key_exists($key, $index['alias']) && isset($index['alias'][$key]))
  {
    return array('id' => $index['alias'][$key], 'method' => 'alias', 'candidates' => array());
  }

  foreach (array('by_full', 'by_name') as $kind)
  {
    if (isset($index[$kind][$key]))
    {
      $ids = array_values(array_unique($index[$kind][$key]));
      if (count($ids) == 1)
      {
        return array('id' => $ids[0], 'method' => 'esatto', 'candidates' => array());
      }
      return array('id' => null, 'method' => 'ambigua', 'candidates' => $ids);
    }
  }

  // Nome simile: uguale ignorando parole come "Lab"/"Aula" (es. "F.S.17 Lab" = "FS17")
  $relaxed = orario_normalize_relaxed($text);
  if ((strlen($relaxed) >= 3) && preg_match('/[a-z]/', $relaxed) && preg_match('/[0-9]/', $relaxed) &&
      isset($index['relaxed'][$relaxed]))
  {
    $ids = array_values(array_unique($index['relaxed'][$relaxed]));
    if (count($ids) == 1)
    {
      return array('id' => $ids[0], 'method' => 'simile', 'candidates' => array());
    }
    return array('id' => null, 'method' => 'ambigua', 'candidates' => $ids);
  }

  // Non trovata: propone le aule piu' simili
  $scores = array();
  foreach ($rooms as $room)
  {
    similar_text($key, orario_normalize($room['room_name']), $pct);
    if ($pct >= 50)
    {
      $scores[$room['id']] = $pct;
    }
  }
  arsort($scores);
  $result['candidates'] = array_slice(array_keys($scores), 0, 3);
  return $result;
}


// Divide un campo LOCATION con piu' aule ("C.1.08, F.S.17 Lab")
function orario_location_parts(string $location) : array
{
  $parts = array();
  foreach (preg_split('/\s*[,;]\s*/u', $location) as $p)
  {
    $p = trim($p);
    if ($p !== '')
    {
      $parts[] = $p;
    }
  }
  return $parts;
}


// Dal nome del calendario EDT ("Calendario - F.S.17 Lab - dal 01 settembre ...") ricava l'entita'
// (aula, classe o docente) a cui il calendario si riferisce; null se il nome non ha quel formato.
function orario_calendar_entity(string $calname) : ?string
{
  if (preg_match('/^\s*Calendario\s*-\s*(.+?)\s*-\s*dal\b/iu', $calname, $m))
  {
    return trim($m[1]);
  }
  return null;
}


// Testo che descrive l'aula nell'evento: LOCATION oppure "Aula: xxx" nel titolo/descrizione
function orario_location_text(array $event, string $summary, string $description) : string
{
  if (isset($event['LOCATION'][0]))
  {
    $loc = trim(orario_unescape_text($event['LOCATION'][0]['value']));
    if ($loc !== '')
    {
      return $loc;
    }
  }
  foreach (array($summary, $description) as $text)
  {
    if (preg_match('/Aul[ae]\s*:\s*(.+)$/iu', $text, $m))
    {
      return trim(strtok($m[1], "\n"));
    }
  }
  return '';
}


/* ---------------------------------------------------------------------------
 * Nome della prenotazione
 * ------------------------------------------------------------------------- */

function orario_booking_name(string $summary, string $format) : string
{
  // Come nell'import attuale: toglie "Aula: ..." dal titolo
  // (nei file EDT "Aula:"/"Aule:" e' attaccato alla classe, es. "1INTCAula: F.S.17 Lab")
  $name = preg_replace('/\s*Aul[ae]\s*:.*$/isu', '', $summary);
  $name = trim(preg_replace('/\s+/u', ' ', $name));
  $name = trim($name, " -–");

  if ($format === 'breve')
  {
    $parts = preg_split('/\s*-\s*/u', $name);
    $subject = trim($parts[0] ?? '');
    $class = '';
    foreach (array_slice($parts, 1) as $part)
    {
      if (preg_match('/^([0-9][A-Z]{2,5})\b/u', trim($part), $m))
      {
        $class = $m[1];
        break;
      }
    }
    if ($subject !== '')
    {
      $name = $subject . (($class !== '' && $class !== $subject) ? " - $class" : '');
    }
  }
  return $name;
}


/* ---------------------------------------------------------------------------
 * Analisi
 * ------------------------------------------------------------------------- */

/*
 * Giorni di chiusura scritti a mano, separati da virgole o a capo:
 *   2026-12-08            oppure 08/12/2026
 *   2026-12-23..2027-01-06 oppure 23/12/2026-06/01/2027
 * Restituisce una lista di array(da, a) in formato Y-m-d.
 */
function orario_parse_closures(string $text, array &$errors) : array
{
  $result = array();
  $date = '(\d{4}-\d{2}-\d{2}|\d{1,2}\/\d{1,2}\/\d{4})';
  $to_ymd = function(string $d) : ?string {
    if (preg_match('/^(\d{1,2})\/(\d{1,2})\/(\d{4})$/', $d, $m))
    {
      $d = sprintf('%04d-%02d-%02d', $m[3], $m[2], $m[1]);
    }
    $dt = DateTimeImmutable::createFromFormat('!Y-m-d', $d);
    return (($dt !== false) && ($dt->format('Y-m-d') === $d)) ? $d : null;
  };
  foreach (preg_split('/[\r\n,;]+/', $text) as $item)
  {
    $item = trim($item);
    if ($item === '')
    {
      continue;
    }
    if (preg_match("/^$date\s*(?:\.\.|-|–|al)\s*$date$/u", $item, $m))
    {
      $from = $to_ymd($m[1]);
      $to = $to_ymd($m[2]);
    }
    elseif (preg_match("/^$date$/", $item, $m))
    {
      $from = $to = $to_ymd($m[1]);
    }
    else
    {
      $from = $to = null;
    }
    if (!isset($from) || !isset($to) || ($from > $to))
    {
      $errors[] = "Giorno di chiusura non valido: '$item' (usa ad es. 2026-12-08 oppure 23/12/2026-06/01/2027).";
      continue;
    }
    $result[] = array($from, $to);
  }
  return $result;
}


function orario_is_closed(int $ts, array $closures) : bool
{
  $d = date('Y-m-d', $ts);
  foreach ($closures as list($from, $to))
  {
    if (($d >= $from) && ($d <= $to))
    {
      return true;
    }
  }
  return false;
}


function orario_problem(array &$occ, string $level, string $msg) : void
{
  foreach ($occ['problems'] as $p)
  {
    if ($p['msg'] === $msg)
    {
      return;
    }
  }
  $occ['problems'][] = array('level' => $level, 'msg' => $msg);
}


function orario_has_error(array $occ) : bool
{
  foreach ($occ['problems'] as $p)
  {
    if ($p['level'] === ORARIO_ERROR)
    {
      return true;
    }
  }
  return false;
}


// Opzioni di default
function orario_default_options() : array
{
  global $default_type;
  return array(
    'room_mode'     => 'auto',      // auto | fissa
    'room_id'       => 0,           // aula per la modalita' fissa
    'date_from'     => date('Y-m-d'),
    'date_to'       => orario_default_end_date(),
    'rounding'      => 'ora',       // ora | slot | nessuno
    'name_format'   => 'completo',  // completo | breve
    'type'          => $default_type,
    'merge_same'    => true,        // unisce lezioni contemporanee nella stessa aula
    'skip_holidays' => true,        // salta i giorni festivi configurati in MRBS
    'delete_scope'  => 'file',      // file | tutte
    'chiusure'      => (string) (orario_var_get('orario_chiusure') ?? ''),   // giorni senza lezione
  );
}


function orario_sanitize_options(array $opt) : array
{
  global $booking_types;
  $def = orario_default_options();
  $o = array_merge($def, array_intersect_key($opt, $def));

  $o['room_mode']    = in_array($o['room_mode'], array('auto', 'fissa'), true) ? $o['room_mode'] : 'auto';
  $o['room_id']      = (int) $o['room_id'];
  $o['rounding']     = in_array($o['rounding'], array('ora', 'slot', 'nessuno'), true) ? $o['rounding'] : 'ora';
  $o['name_format']  = in_array($o['name_format'], array('completo', 'breve'), true) ? $o['name_format'] : 'completo';
  $o['delete_scope'] = in_array($o['delete_scope'], array('file', 'tutte'), true) ? $o['delete_scope'] : 'file';
  $o['merge_same']   = (bool) $o['merge_same'];
  $o['skip_holidays']= (bool) $o['skip_holidays'];
  $o['chiusure']     = utf8_substr(trim((string) $o['chiusure']), 0, 4000);
  if (empty($booking_types) || !in_array($o['type'], $booking_types, true))
  {
    $o['type'] = $def['type'];
  }
  foreach (array('date_from', 'date_to') as $k)
  {
    $d = DateTimeImmutable::createFromFormat('!Y-m-d', (string)$o[$k]);
    if (($d === false) || ($d->format('Y-m-d') !== $o[$k]))
    {
      $o[$k] = $def[$k];
    }
  }
  return $o;
}


// Carica nelle variabili globali le impostazioni di un'area, solo se non sono gia' quelle
function orario_load_area_settings(int $area_id, bool $force = false) : void
{
  static $loaded = null;
  if ($force || ($loaded !== $area_id))
  {
    get_area_settings($area_id);
    $loaded = $area_id;
  }
}


// Impostazioni d'area (orari, risoluzione) con cache
function orario_area_info(int $area_id) : array
{
  global $morningstarts, $morningstarts_minutes, $eveningends, $eveningends_minutes;
  global $resolution, $enable_periods;
  static $cache = array();
  if (!isset($cache[$area_id]))
  {
    orario_load_area_settings($area_id);
    $cache[$area_id] = array(
      'morningstarts' => (int)$morningstarts,
      'morningstarts_minutes' => (int)$morningstarts_minutes,
      'eveningends' => (int)$eveningends,
      'eveningends_minutes' => (int)$eveningends_minutes,
      'resolution' => (int)$resolution,
      'enable_periods' => (bool)$enable_periods,
    );
  }
  return $cache[$area_id];
}


/*
 * Analizza il file e costruisce il piano di importazione.  Non scrive nel database.
 */
function orario_analyse(string $path, array $opt) : array
{
  $opt = orario_sanitize_options($opt);
  $now = time();
  $tz_local = new DateTimeZone(date_default_timezone_get());
  $from_ts = DateTimeImmutable::createFromFormat('!Y-m-d', $opt['date_from'], $tz_local)->getTimestamp();
  $to_ts   = DateTimeImmutable::createFromFormat('!Y-m-d', $opt['date_to'], $tz_local)->modify('+1 day')->getTimestamp();
  $window_start = max($now, $from_ts);
  $marker = orario_uid_marker();
  $shift_limit = 60 * (int) orario_setting('orario_shift_warning_minutes', 15);
  $max_duration = 3600 * (int) orario_setting('orario_max_duration_hours', 8);
  $mrbs_user = session()->getCurrentUser();
  $username = isset($mrbs_user) ? $mrbs_user->username : '';

  $plan = array(
    'options'        => $opt,
    'file_problems'  => array(),   // errori/avvisi generali sul file (stringhe)
    'file_blocking'  => array(),   // errori che impediscono qualunque importazione
    'calendar_names' => array(),
    'n_events'       => 0,
    'excluded'       => array(),   // motivo => numero
    'occurrences'    => array(),
    'to_delete'      => array(),   // righe entry da eliminare
    'unchanged'      => 0,
    'rooms'          => array(),   // room_id => contatori
    'window'         => array($window_start, $to_ts),
  );

  if ($from_ts >= $to_ts)
  {
    $plan['file_blocking'][] = "La data di fine periodo e' precedente a quella di inizio.";
    return orario_finalize_plan($plan);
  }
  if ($to_ts <= $now)
  {
    $plan['file_blocking'][] = "Il periodo scelto e' interamente nel passato.";
    return orario_finalize_plan($plan);
  }

  $closure_errors = array();
  $closures = orario_parse_closures($opt['chiusure'], $closure_errors);
  $suspensions = orario_get_suspensions();
  foreach ($closure_errors as $e)
  {
    $plan['file_blocking'][] = $e;
  }

  $rooms = orario_get_rooms();
  if (empty($rooms))
  {
    $plan['file_blocking'][] = "In MRBS non ci sono aule.";
    return orario_finalize_plan($plan);
  }
  $room_index = orario_build_room_index($rooms);
  foreach ($rooms as $room)
  {
    $plan['room_names'][$room['id']] = $room['room_name'] . ' (' . $room['area_name'] . ')';
  }
  foreach ($room_index['bad_alias'] ?? array() as $alias)
  {
    $plan['file_problems'][] = "L'alias '$alias' in \$orario_room_aliases punta a un'aula inesistente.";
  }

  if ($opt['room_mode'] === 'fissa')
  {
    if (!isset($rooms[$opt['room_id']]))
    {
      $plan['file_blocking'][] = "Seleziona l'aula a cui si riferisce il file.";
      return orario_finalize_plan($plan);
    }
  }

  // Lettura con filtro: per ogni evento si raccolgono le statistiche per calendario (servono a
  // capire di quale aula e' il file) e si scartano subito le lezioni fuori dal periodo.
  $cal_events = array();
  $cal_parts = array();
  $pre_excluded = array();
  $filter_warnings = array();
  $ignored_cal = array();      // calname => true se e' il calendario di un'aula segnata "Ignora"
  $ignored_in_period = array(); // calname => lezioni nel periodo scartate subito
  $filter = function(array $event) use (&$pre_excluded, &$filter_warnings, &$ignored_cal,
                                        &$ignored_in_period, $window_start, $from_ts, $now, $to_ts, $opt, $room_index, $rooms) : bool {
    $cn = $event['_calname'];
    // Le ripetizioni e le loro eccezioni si tengono sempre (si espandono dopo)
    if (isset($event['RRULE']) || isset($event['RECURRENCE-ID']) || !isset($event['DTSTART'][0]))
    {
      return true;
    }
    $start = orario_parse_datetime($event['DTSTART'][0], $filter_warnings);
    if (!isset($start) || $start[1])
    {
      return true;   // gestiti (ed eventualmente segnalati) piu' avanti
    }
    $ts = $start[0]->getTimestamp();
    $reason = null;
    if ($ts < $now)
    {
      $reason = 'lezioni gia\' iniziate o passate';
    }
    elseif ($ts < $from_ts)
    {
      $reason = 'lezioni prima dell\'inizio del periodo';
    }
    elseif ($ts >= $to_ts)
    {
      $reason = 'lezioni dopo la fine del periodo';
    }
    if (isset($reason))
    {
      $pre_excluded[$reason] = ($pre_excluded[$reason] ?? 0) + 1;
      return false;
    }
    // Calendari di aule che hai segnato "Ignora": non serve tenerne le lezioni in memoria
    if ($opt['room_mode'] !== 'fissa')
    {
      if (!isset($ignored_cal[$cn]))
      {
        $entity = ($cn !== '') ? orario_calendar_entity($cn) : null;
        $ignored_cal[$cn] = isset($entity) && (orario_resolve_room($entity, $room_index, $rooms)['method'] === 'ignorata');
      }
      if ($ignored_cal[$cn])
      {
        $ignored_in_period[$cn] = ($ignored_in_period[$cn] ?? 0) + 1;
        $reason = "lezioni di aule non gestite in MRBS (non associate o ignorate)";
        $pre_excluded[$reason] = ($pre_excluded[$reason] ?? 0) + 1;
        return false;
      }
    }
    return true;
  };
  // Prima passata sul file: statistiche per calendario (per capire di quale aula e' ogni calendario)
  // ed eventi che modificano o annullano singole ripetizioni (RECURRENCE-ID).  Nessun evento resta in memoria.
  $n_total = 0;
  $overrides = array();
  $tz_warnings = array();
  foreach (orario_iter_events($path, $plan['file_problems'], $plan['calendar_names']) as $event)
  {
    $n_total++;
    $cn = $event['_calname'];
    $cal_events[$cn] = ($cal_events[$cn] ?? 0) + 1;
    $loc = isset($event['LOCATION'][0]) ? orario_unescape_text($event['LOCATION'][0]['value']) : '';
    foreach (array_unique(array_map(__NAMESPACE__ . '\orario_normalize', orario_location_parts($loc))) as $k)
    {
      $cal_parts[$cn][$k] = ($cal_parts[$cn][$k] ?? 0) + 1;
    }
    if (isset($event['RECURRENCE-ID'][0]) && isset($event['UID'][0]))
    {
      $rid = orario_parse_datetime($event['RECURRENCE-ID'][0], $tz_warnings);
      if (isset($rid))
      {
        $overrides[trim($event['UID'][0]['value']) . '|' . $rid[0]->getTimestamp()] = true;
      }
    }
  }
  $plan['n_events'] = $n_total;
  if ($n_total == 0)
  {
    $plan['file_blocking'][] = "Il file non contiene eventi (VEVENT).";
    return orario_finalize_plan($plan);
  }

  // Associazione nomi del file -> aule MRBS (mostrata in anteprima e modificabile)
  $mapping = array();
  $resolve = function(string $text) use (&$mapping, $room_index, $rooms) : array {
    $key = orario_normalize($text);
    if (!isset($mapping[$key]))
    {
      $r = orario_resolve_room($text, $room_index, $rooms);
      $r['text'] = $text;
      $r['count'] = 0;
      $r['calendar'] = false;
      $r['used'] = false;      // true se da questo nome dipende l'aula di qualche lezione
      $r['in_period'] = 0;     // lezioni nel periodo scelto
      $mapping[$key] = $r;
    }
    return $mapping[$key];
  };

  // A quale aula si riferisce ciascun calendario?  I file EDT per aula si chiamano
  // "Calendario - <aula> - dal ...": in quel caso ogni lezione del file va SOLO in quell'aula
  // (le altre aule indicate nelle lezioni con piu' aule hanno il loro calendario).
  $owners = array();
  $unknown_cals = array();
  foreach ($cal_events as $cn => $n)
  {
    $entity = ($cn !== '') ? orario_calendar_entity($cn) : null;
    if (!isset($entity) && ($cn !== ''))
    {
      // Calendario chiamato semplicemente con il nome dell'aula
      $r0 = orario_resolve_room($cn, $room_index, $rooms);
      if (isset($r0['id']) && in_array($r0['method'], array('esatto', 'associata', 'alias'), true))
      {
        $entity = $cn;
      }
    }
    if ($opt['room_mode'] === 'fissa')
    {
      $owners[$cn] = array('kind' => 'room', 'id' => $opt['room_id'], 'text' => $rooms[$opt['room_id']]['room_name']);
      if (isset($entity))
      {
        $r = $resolve($entity);
        if (isset($r['id']) && ($r['id'] !== $opt['room_id']))
        {
          $plan['file_blocking'][] = "Il file e' il calendario di '$entity', che corrisponde all'aula '" .
                                     $rooms[$r['id']]['room_name'] . "', ma hai selezionato '" .
                                     $rooms[$opt['room_id']]['room_name'] . "'. Controlla il file.";
        }
      }
      continue;
    }
    if (!isset($entity))
    {
      $owners[$cn] = array('kind' => 'none');
      continue;
    }
    $r = $resolve($entity);
    $ekey = orario_normalize($entity);
    $in_locations = $cal_parts[$cn][$ekey] ?? 0;
    if (isset($r['id']))
    {
      $mapping[$ekey]['calendar'] = true;
      $mapping[$ekey]['used'] = true;
      $owners[$cn] = array('kind' => 'room', 'id' => $r['id'], 'text' => $entity, 'key' => $ekey);
      $plan['file_problems'][] = "Calendario dell'aula '$entity': le lezioni vengono assegnate a '" .
                                 $rooms[$r['id']]['room_name'] . " (" . $rooms[$r['id']]['area_name'] . ")'.";
    }
    elseif ($in_locations >= 0.9 * $n)
    {
      $mapping[$ekey]['calendar'] = true;
      $mapping[$ekey]['used'] = true;
      $mapping[$ekey]['in_period'] += $ignored_in_period[$cn] ?? 0;
      $owners[$cn] = array('kind' => 'room_unknown', 'text' => $entity, 'key' => $ekey);
      if ($r['method'] !== 'ignorata')
      {
        if (count($cal_events) > 1)
        {
          // Import massivo (ZIP con tutte le aule): le aule non gestite in MRBS si saltano
          $unknown_cals[] = $entity;
        }
        else
        {
          $plan['file_blocking'][] = "Il file e' il calendario dell'aula '$entity', che non e' associata a nessuna aula di MRBS: " .
                                     "scegli l'aula corrispondente nella tabella \"Associazione aule\" qui sotto.";
        }
      }
    }
    else
    {
      // Calendario di una classe o di un docente
      unset($mapping[$ekey]);
      $owners[$cn] = array('kind' => 'entity', 'text' => $entity);
      $plan['file_problems'][] = "Il calendario '$entity' non e' quello di un'aula (classe o docente?): le lezioni vengono " .
                                 "assegnate alle aule indicate in ciascuna lezione e quelle importate in precedenza NON vengono rimosse.";
    }
  }
  if (!empty($unknown_cals))
  {
    sort($unknown_cals, SORT_NATURAL | SORT_FLAG_CASE);
    $plan['file_problems'][] = count($unknown_cals) . " calendari sono di aule che non risultano in MRBS e NON vengono importati: " .
                               implode(', ', $unknown_cals) . ". Se qualcuna va gestita, associala nella tabella \"Associazione aule\"; " .
                               "altrimenti usa \"Ignora tutte le aule non trovate\" per non vederle piu' segnalate.";
  }
  $delete_rooms = array();


  $uids_seen = array();
  $no_location = 0;
  $considered = 0;
  $seq = 0;
  $excluded = $pre_excluded;
  $add_excluded = function(string $reason, int $n = 1) use (&$excluded) {
    $excluded[$reason] = ($excluded[$reason] ?? 0) + $n;
  };

  // Seconda passata: ogni evento viene elaborato appena letto
  $ignore_problems = array();
  $ignore_names = array();
  foreach (orario_iter_events($path, $ignore_problems, $ignore_names) as $event)
  {
    if (!$filter($event))
    {
      continue;
    }
    $line = $event['_line'];
    $uid = isset($event['UID'][0]) ? trim($event['UID'][0]['value']) : '';
    $summary = isset($event['SUMMARY'][0]) ? trim(orario_unescape_text($event['SUMMARY'][0]['value'])) : '';
    $description = isset($event['DESCRIPTION'][0]) ? trim(str_replace("\r\n", "\n", orario_unescape_text($event['DESCRIPTION'][0]['value']))) : '';
    $status = isset($event['STATUS'][0]) ? strtoupper(trim($event['STATUS'][0]['value'])) : '';
    $is_override = isset($event['RECURRENCE-ID'][0]);

    $base = array(
      'line' => $line, 'uid' => $uid, 'recur_id' => null, 'summary' => $summary,
      'description' => $description, 'location' => '', 'name' => '',
      'orig_start' => null, 'orig_end' => null, 'start' => null, 'end' => null,
      'room_id' => null, 'problems' => array(), 'status' => 'create', 'entry_id' => null,
      'private' => false, 'tentative' => ($status === 'TENTATIVE'),
    );
    if (isset($event['CLASS'][0]))
    {
      $base['private'] = in_array(strtoupper(trim($event['CLASS'][0]['value'])), array('PRIVATE', 'CONFIDENTIAL'), true);
    }

    if ($status === 'CANCELLED')
    {
      $add_excluded('eventi annullati nel file (STATUS:CANCELLED)');
      continue;
    }

    // --- Orari
    $occ_list = array();
    $event_error = null;
    if (!isset($event['DTSTART'][0]))
    {
      $event_error = "manca l'orario di inizio (DTSTART)";
    }
    else
    {
      $start = orario_parse_datetime($event['DTSTART'][0], $tz_warnings);
      if (!isset($start))
      {
        $event_error = "orario di inizio non valido: '" . $event['DTSTART'][0]['value'] . "'";
      }
      elseif ($start[1])
      {
        // Evento di un giorno intero (es. vacanze, gite): non e' una lezione
        $add_excluded('eventi di giornata intera (non sono lezioni)');
        continue;
      }
      else
      {
        $duration = null;
        if (isset($event['DTEND'][0]))
        {
          $end = orario_parse_datetime($event['DTEND'][0], $tz_warnings);
          if (!isset($end) || $end[1])
          {
            $event_error = "orario di fine non valido: '" . $event['DTEND'][0]['value'] . "'";
          }
          else
          {
            $duration = $end[0]->getTimestamp() - $start[0]->getTimestamp();
          }
        }
        elseif (isset($event['DURATION'][0]))
        {
          $duration = orario_parse_duration($event['DURATION'][0]['value']);
          if (!isset($duration))
          {
            $event_error = "durata non valida: '" . $event['DURATION'][0]['value'] . "'";
          }
        }
        else
        {
          $event_error = "manca l'orario di fine (DTEND)";
        }

        if (!isset($event_error))
        {
          if ($duration <= 0)
          {
            $event_error = "l'orario di fine (" . $start[0]->modify("$duration seconds")->format('H:i') .
                           ") non e' successivo a quello di inizio (" . $start[0]->format('H:i') . ")";
          }
          elseif (isset($event['RRULE'][0]) && !$is_override)
          {
            $starts = orario_expand_rrule($event['RRULE'][0]['value'], $start[0], $to_ts, $tz_warnings);
            if (is_string($starts))
            {
              $event_error = $starts;
            }
            else
            {
              // Date escluse (EXDATE)
              $exdates = array();
              $exdays = array();
              foreach ($event['EXDATE'] ?? array() as $exprop)
              {
                foreach (explode(',', $exprop['value']) as $v)
                {
                  $ex = orario_parse_datetime(array('value' => $v, 'params' => $exprop['params']), $tz_warnings);
                  if (!isset($ex))
                  {
                    continue;
                  }
                  if ($ex[1])
                  {
                    $exdays[$ex[0]->format('Y-m-d')] = true;
                  }
                  else
                  {
                    $exdates[$ex[0]->getTimestamp()] = true;
                  }
                }
              }
              foreach ($starts as $s)
              {
                $ts = $s->getTimestamp();
                if (isset($exdates[$ts]) || isset($exdays[$s->format('Y-m-d')]))
                {
                  continue;
                }
                if (($uid !== '') && isset($overrides["$uid|$ts"]))
                {
                  continue;   // sostituita da un evento con RECURRENCE-ID
                }
                $occ_list[] = array($ts, $ts + $duration, gmdate('Ymd\THis\Z', $ts));
              }
            }
          }
          else
          {
            $ts = $start[0]->getTimestamp();
            $recur = null;
            if ($is_override)
            {
              $rid = orario_parse_datetime($event['RECURRENCE-ID'][0], $tz_warnings);
              $recur = isset($rid) ? gmdate('Ymd\THis\Z', $rid[0]->getTimestamp()) : null;
            }
            $occ_list[] = array($ts, $ts + $duration, $recur);
          }
        }
      }
    }

    if (isset($event_error))
    {
      $occ = $base;
      orario_problem($occ, ORARIO_ERROR, $event_error);
      $occ['n'] = $seq++;
      $occ['name'] = orario_booking_name($summary, $opt['name_format']);
      $plan['occurrences'][] = $occ;
      continue;
    }

    // UID duplicati (stesso UID senza RECURRENCE-ID ripetuto)
    if ($uid === '')
    {
      $uid = 'orario-' . md5($summary . '|' . $line);
      $base['uid'] = $uid;
      $base['no_uid'] = true;
    }
    elseif (!$is_override)
    {
      if (isset($uids_seen[$uid]))
      {
        orario_problem($base, ORARIO_WARNING, "UID ripetuto nel file (gia' visto alla riga " . $uids_seen[$uid] . ")");
      }
      else
      {
        $uids_seen[$uid] = $line;
      }
    }

    // --- Aula
    $considered++;
    $location = orario_location_text($event, $summary, $description);
    $base['location'] = $location;
    $parts = orario_location_parts($location);
    foreach ($parts as $part)
    {
      $resolve($part);
      $mapping[orario_normalize($part)]['count']++;
    }
    $owner = $owners[$event['_calname'] ?? ''] ?? array('kind' => 'none');
    $room_ids = array();
    $skip_reason = null;

    if ($owner['kind'] === 'room')
    {
      $room_ids = array($owner['id']);
      $delete_rooms[$owner['id']] = true;
      if (!empty($parts))
      {
        $found = false;
        foreach ($parts as $part)
        {
          $r = $resolve($part);
          if ((isset($r['id']) && ($r['id'] === $owner['id'])) ||
              (orario_normalize($part) === orario_normalize($owner['text'])))
          {
            $found = true;
          }
        }
        if (!$found)
        {
          orario_problem($base, ORARIO_ERROR, "la lezione e' indicata nell'aula '$location' e non in '" .
                                              $rooms[$owner['id']]['room_name'] . "'");
        }
      }
    }
    elseif ($owner['kind'] === 'room_unknown')
    {
      $skip_reason = "lezioni di aule non gestite in MRBS (non associate o ignorate)";
    }
    elseif (empty($parts))
    {
      $no_location++;
      orario_problem($base, ORARIO_ERROR, "l'evento non indica l'aula (LOCATION vuota): usa la modalita' 'aula fissa'");
    }
    else
    {
      foreach ($parts as $part)
      {
        $r = $resolve($part);
        $mapping[orario_normalize($part)]['used'] = true;
        if (isset($r['id']) && !in_array($r['id'], $room_ids, true))
        {
          $room_ids[] = $r['id'];
        }
      }
      if (empty($room_ids))
      {
        $skip_reason = "lezioni in aule non presenti in MRBS o ignorate (vedi Associazione aule)";
      }
      elseif ($owner['kind'] === 'none')
      {
        foreach ($room_ids as $rid)
        {
          $delete_rooms[$rid] = true;
        }
      }
    }

    $name = orario_booking_name($summary, $opt['name_format']);
    if ($name === '')
    {
      $name = ($summary !== '') ? $summary : 'Lezione';
      orario_problem($base, ORARIO_WARNING, "titolo vuoto: usato '$name'");
    }
    $maxlen = maxlength('entry.name') ?? 80;
    if (utf8_strlen($name) > $maxlen)
    {
      $name = utf8_substr($name, 0, $maxlen);
      orario_problem($base, ORARIO_WARNING, "titolo troncato a $maxlen caratteri");
    }
    $base['name'] = $name;

    if (empty($room_ids))
    {
      $room_ids = array(null);
    }

    foreach ($occ_list as list($s, $e, $recur))
    {
      // Filtri sul periodo (non sono errori)
      if ($s < $now)
      {
        $add_excluded('lezioni gia\' iniziate o passate', count($room_ids));
        continue;
      }
      if ($s < $from_ts)
      {
        $add_excluded('lezioni prima dell\'inizio del periodo', count($room_ids));
        continue;
      }
      if ($s >= $to_ts)
      {
        $add_excluded('lezioni dopo la fine del periodo', count($room_ids));
        continue;
      }
      // Conteggio per l'elenco delle aule
      if (isset($owner['key']))
      {
        $mapping[$owner['key']]['in_period']++;
      }
      else
      {
        foreach ($parts as $part)
        {
          $mapping[orario_normalize($part)]['in_period']++;
        }
      }
      if (isset($skip_reason))
      {
        $add_excluded($skip_reason);
        continue;
      }
      if (orario_is_closed($s, $closures))
      {
        $add_excluded('lezioni nei giorni di chiusura indicati', count($room_ids));
        continue;
      }

      foreach ($room_ids as $room_id)
      {
        $occ = $base;
        $occ['n'] = $seq++;
        $occ['recur_id'] = $recur;
        $occ['orig_start'] = $s;
        $occ['orig_end'] = $e;
        $occ['room_id'] = $room_id;
        $occ['start'] = $s;
        $occ['end'] = $e;

        if (isset($room_id))
        {
          $room = $rooms[$room_id];
          if (!empty($room['room_disabled']) || !empty($room['area_disabled']))
          {
            orario_problem($occ, ORARIO_ERROR, "l'aula '" . $room['room_name'] . "' e' disattivata in MRBS");
          }
          $area = orario_area_info($room['area_id']);
          if ($area['enable_periods'])
          {
            orario_problem($occ, ORARIO_ERROR, "l'area '" . $room['area_name'] . "' usa i periodi e non gli orari: import non supportato");
          }
          else
          {
            // Lezioni interamente fuori dall'orario dell'area (es. corsi serali): non si prenotano in MRBS
            list($day_start, $day_end) = orario_area_day_bounds($area, $s);
            if (($s >= $day_end) || ($e <= $day_start))
            {
              $add_excluded("lezioni fuori dall'orario delle aree MRBS (es. corsi serali)");
              continue;
            }
            orario_round($occ, $opt['rounding'], $area);
            // Lezioni sospese (es. assemblea di istituto): non vanno ricreate dal reimport.
            // Si confrontano gli orari arrotondati, cioe' come sono (o sarebbero) salvati in MRBS.
            if (orario_is_suspended($occ['start'], $occ['end'], $room['area_id'], $suspensions))
            {
              $add_excluded('lezioni sospese (assemblee, vedi pagina Sospensione lezioni)');
              continue;
            }
            if ((abs($occ['start'] - $s) > $shift_limit) || (abs($occ['end'] - $e) > $shift_limit))
            {
              orario_problem($occ, ORARIO_WARNING, "l'arrotondamento sposta la lezione da " .
                             orario_fmt_time($s) . '–' . orario_fmt_time($e) . " a " .
                             orario_fmt_time($occ['start']) . '–' . orario_fmt_time($occ['end']));
            }
            orario_check_times($occ, $area, $room, $max_duration);
          }

          // Vincolo personalizzato: area prenotabile solo nella data indicata nella chiave di ordinamento
          if (function_exists(__NAMESPACE__ . '\is_data_invalid') && isset($occ['start']) &&
              is_data_invalid((string)$room['area_sort_key'], $occ['start']))
          {
            orario_problem($occ, ORARIO_ERROR, "l'area '" . $room['area_name'] . "' e' prenotabile solo il giorno indicato nella sua chiave di ordinamento");
          }

          // Festivi configurati in MRBS
          $md = new DateTime();
          $md->setTimestamp($occ['start']);
          if ($md->isHoliday())
          {
            if ($opt['skip_holidays'])
            {
              $add_excluded('lezioni in giorni festivi/chiusura (da $holidays di MRBS)');
              continue;
            }
            orario_problem($occ, ORARIO_WARNING, "giorno festivo secondo la configurazione di MRBS");
          }

          // Regole di MRBS (tipi non ammessi, durata massima, ecc.)
          if (!orario_has_error($occ))
          {
            orario_load_area_settings($room['area_id']);   // mrbsCheckPolicy usa le impostazioni dell'area
            $policy = mrbsCheckPolicy(array(
              'room_id' => $room_id, 'start_time' => $occ['start'], 'end_time' => $occ['end'],
              'type' => $opt['type'], 'create_by' => $username, 'name' => $name,
              'awaiting_approval' => false, 'private' => $occ['private'], 'tentative' => $occ['tentative'],
            ));
            foreach (array('errors' => ORARIO_ERROR, 'notices' => ORARIO_WARNING) as $k => $level)
            {
              foreach ($policy[$k] as $msg)
              {
                orario_problem($occ, $level, 'regola MRBS: ' . html_entity_decode(strip_tags($msg), ENT_QUOTES, 'UTF-8'));
              }
            }
          }
        }

        $plan['occurrences'][] = $occ;
      }
    }
  }

  foreach (array_unique($tz_warnings) as $w)
  {
    $plan['file_problems'][] = $w;
  }
  if (($opt['room_mode'] === 'auto') && ($no_location > 0) && ($no_location == $considered))
  {
    $plan['file_blocking'][] = "Nessun evento del file indica l'aula (LOCATION): probabilmente e' l'orario di una sola aula. " .
                               "Usa la modalita' 'aula fissa' e seleziona l'aula.";
  }

  $plan['excluded'] = $excluded;

  orario_check_internal_overlaps($plan, $opt);
  $plan['room_mapping'] = $mapping;
  $plan['delete_rooms'] = $delete_rooms;
  orario_compare_with_database($plan, $opt, $marker, $window_start, $to_ts, $rooms);

  return orario_finalize_plan($plan);
}


// Inizio e fine della giornata prenotabile dell'area nel giorno di $ts
function orario_area_day_bounds(array $area, int $ts) : array
{
  $y = (int)date('Y', $ts); $m = (int)date('n', $ts); $d = (int)date('j', $ts);
  return array(mktime($area['morningstarts'], $area['morningstarts_minutes'], 0, $m, $d, $y),
               mktime($area['eveningends'], $area['eveningends_minutes'], 0, $m, $d, $y) + $area['resolution']);
}


function orario_round(array &$occ, string $mode, array $area) : void
{
  if ($mode === 'ora')
  {
    $occ['start'] = (int) (round($occ['start'] / 3600) * 3600);
    $occ['end']   = (int) (round($occ['end'] / 3600) * 3600);
  }
  elseif ($mode === 'slot')
  {
    $first = mktime($area['morningstarts'], $area['morningstarts_minutes'], 0,
                    (int)date('n', $occ['start']), (int)date('j', $occ['start']), (int)date('Y', $occ['start']));
    $occ['start'] = round_t_down($occ['start'], $area['resolution'], $first);
    $occ['end']   = round_t_up($occ['end'], $area['resolution'], $first);
  }
}


function orario_check_times(array &$occ, array $area, array $room, int $max_duration) : void
{
  $s = $occ['start'];
  $e = $occ['end'];
  if ($e <= $s)
  {
    orario_problem($occ, ORARIO_ERROR, "dopo l'arrotondamento la lezione ha durata nulla (" .
                   orario_fmt_time($occ['orig_start']) . '–' . orario_fmt_time($occ['orig_end']) .
                   "): scegli un arrotondamento diverso");
    return;
  }
  if (date('Y-m-d', $s) !== date('Y-m-d', $e - 1))
  {
    orario_problem($occ, ORARIO_ERROR, "la lezione attraversa la mezzanotte");
    return;
  }
  if ($e - $s > $max_duration)
  {
    orario_problem($occ, ORARIO_WARNING, "lezione molto lunga (" . round(($e - $s) / 3600, 1) . " ore)");
  }
  $y = (int)date('Y', $s); $m = (int)date('n', $s); $d = (int)date('j', $s);
  $day_start = mktime($area['morningstarts'], $area['morningstarts_minutes'], 0, $m, $d, $y);
  $day_end   = mktime($area['eveningends'], $area['eveningends_minutes'], 0, $m, $d, $y) + $area['resolution'];
  if (($s < $day_start) || ($e > $day_end))
  {
    orario_problem($occ, ORARIO_ERROR, "esce in parte dall'orario dell'area '" . $room['area_name'] . "' (" .
                   orario_fmt_time($day_start) . '–' . orario_fmt_time($day_end) . "): allunga l'orario dell'area o correggi la lezione");
  }
  if ((int)date('w', $s) === 0)
  {
    orario_problem($occ, ORARIO_WARNING, "lezione di domenica");
  }
}


// Lezioni del file che si sovrappongono tra loro nella stessa aula
function orario_check_internal_overlaps(array &$plan, array $opt) : void
{
  $by_room = array();
  foreach ($plan['occurrences'] as $i => $occ)
  {
    if (isset($occ['room_id']) && isset($occ['start']) && ($occ['end'] > $occ['start']))
    {
      $by_room[$occ['room_id']][] = $i;
    }
  }

  $occs = &$plan['occurrences'];
  foreach ($by_room as $room_id => $list)
  {
    usort($list, function($a, $b) use ($occs) {
      return [$occs[$a]['start'], $occs[$a]['end'], $occs[$a]['n']] <=> [$occs[$b]['start'], $occs[$b]['end'], $occs[$b]['n']];
    });

    // 1. Stesso orario esatto: duplicati o compresenze
    $groups = array();
    foreach ($list as $i)
    {
      $groups[$occs[$i]['start'] . '|' . $occs[$i]['end']][] = $i;
    }
    $remaining = array();
    foreach ($groups as $group)
    {
      $first = $group[0];
      $remaining[] = $first;
      if (count($group) == 1)
      {
        continue;
      }
      $names = array($occs[$first]['name']);
      $descriptions = array($occs[$first]['description']);
      foreach (array_slice($group, 1) as $j)
      {
        if (($occs[$j]['name'] === $occs[$first]['name']) || in_array($occs[$j]['name'], $names, true))
        {
          $occs[$j]['status'] = 'duplicato';
          orario_problem($occs[$j], ORARIO_INFO, "duplicato della riga " . $occs[$first]['line'] . ": importata una sola volta");
        }
        elseif ($opt['merge_same'])
        {
          $occs[$j]['status'] = 'unito';
          $names[] = $occs[$j]['name'];
          if ($occs[$j]['description'] !== '')
          {
            $descriptions[] = $occs[$j]['description'];
          }
          orario_problem($occs[$j], ORARIO_INFO, "unita alla lezione contemporanea della riga " . $occs[$first]['line']);
        }
        else
        {
          $remaining[] = $j;
        }
      }
      if (count($names) > 1)
      {
        $maxlen = maxlength('entry.name') ?? 80;
        $occs[$first]['name'] = utf8_substr(implode(' / ', $names), 0, $maxlen);
        $occs[$first]['description'] = implode("\n---\n", array_unique(array_filter($descriptions, 'strlen')));
        orario_problem($occs[$first], ORARIO_WARNING, "compresenza: unite " . count($names) . " lezioni nello stesso orario");
      }
    }

    // 2. Sovrapposizioni parziali (o compresenze non unite)
    usort($remaining, function($a, $b) use ($occs) {
      return [$occs[$a]['start'], $occs[$a]['end']] <=> [$occs[$b]['start'], $occs[$b]['end']];
    });
    $active = array();
    foreach ($remaining as $i)
    {
      $active = array_values(array_filter($active, function($k) use ($occs, $i) {
        return $occs[$k]['end'] > $occs[$i]['start'];
      }));
      foreach ($active as $k)
      {
        orario_problem($occs[$i], ORARIO_ERROR, "si sovrappone nel file a '" . $occs[$k]['name'] . "' (" .
                       orario_fmt_time($occs[$k]['start']) . '–' . orario_fmt_time($occs[$k]['end']) .
                       ", riga " . $occs[$k]['line'] . ")");
        orario_problem($occs[$k], ORARIO_ERROR, "si sovrappone nel file a '" . $occs[$i]['name'] . "' (" .
                       orario_fmt_time($occs[$i]['start']) . '–' . orario_fmt_time($occs[$i]['end']) .
                       ", riga " . $occs[$i]['line'] . ")");
      }
      $active[] = $i;
    }
  }
  unset($occs);
}


function orario_entry_key(int $room_id, int $start, int $end, string $name, string $description, string $type) : string
{
  // Normalizza spazi e a capo, cosi' le lezioni importate con il vecchio import risultano uguali
  $name = preg_replace('/\s+/u', ' ', trim($name));
  $description = preg_replace('/\s+/u', ' ', trim($description));
  return "$room_id|$start|$end|$type|" . md5($name . "\x00" . $description);
}


// Confronto con le prenotazioni gia' presenti: lezioni invariate, da eliminare, conflitti
function orario_compare_with_database(array &$plan, array $opt, string $marker, int $window_start, int $to_ts, array $rooms) : void
{
  // Aule interessate
  $file_rooms = array();
  foreach ($plan['occurrences'] as $occ)
  {
    if (isset($occ['room_id']))
    {
      $file_rooms[$occ['room_id']] = true;
    }
  }
  if ($opt['room_mode'] === 'fissa')
  {
    $delete_rooms = array($opt['room_id'] => true);
  }
  elseif ($opt['delete_scope'] === 'tutte')
  {
    $delete_rooms = array_fill_keys(array_keys($rooms), true);
  }
  else
  {
    // Solo le aule di cui il file contiene l'orario completo (vedi orario_analyse)
    $delete_rooms = $plan['delete_rooms'] ?? array();
  }
  $all_rooms = array_keys($file_rooms + $delete_rooms);
  if (empty($all_rooms))
  {
    return;
  }

  // Tutte le prenotazioni delle aule interessate che toccano il periodo
  $existing = array();
  foreach (array_chunk($all_rooms, 200) as $chunk)
  {
    $placeholders = implode(',', array_fill(0, count($chunk), '?'));
    $sql = "SELECT id, room_id, start_time, end_time, name, description, type, create_by,
                   modified_by, ical_uid, repeat_id, entry_type
              FROM " . _tbl('entry') . "
             WHERE room_id IN ($placeholders)
               AND end_time > ?
               AND start_time < ?
          ORDER BY room_id, start_time";
    $res = db()->query($sql, array_merge($chunk, array($window_start, $to_ts)));
    while (false !== ($row = $res->next_row_keyed()))
    {
      foreach (array('id', 'room_id', 'start_time', 'end_time', 'entry_type') as $k)
      {
        $row[$k] = (int) $row[$k];
      }
      $row['repeat_id'] = isset($row['repeat_id']) ? (int)$row['repeat_id'] : null;
      $row['description'] = (string) $row['description'];
      $existing[$row['id']] = $row;
    }
  }

  // Lezioni importate in precedenza che possono essere sostituite
  $replaceable = array();   // key => [ids]
  $deletable = array();
  foreach ($existing as $id => $row)
  {
    if (($marker !== '') && str_contains($row['ical_uid'], $marker) &&
        isset($delete_rooms[$row['room_id']]) &&
        ($row['start_time'] >= $window_start) && ($row['start_time'] < $to_ts))
    {
      $deletable[$id] = true;
      $replaceable[orario_entry_key($row['room_id'], $row['start_time'], $row['end_time'],
                                    $row['name'], $row['description'], $row['type'])][] = $id;
    }
  }

  // Lezioni invariate: restano come sono (si conserva l'id, eventuali iscritti, ecc.)
  foreach ($plan['occurrences'] as &$occ)
  {
    if (($occ['status'] !== 'create') || !isset($occ['room_id']) || !isset($occ['start']) || ($occ['end'] <= $occ['start']))
    {
      continue;
    }
    $key = orario_entry_key($occ['room_id'], $occ['start'], $occ['end'], $occ['name'], $occ['description'], $opt['type']);
    if (!empty($replaceable[$key]))
    {
      $occ['entry_id'] = array_shift($replaceable[$key]);
      unset($deletable[$occ['entry_id']]);
      $occ['status'] = 'invariata';
      // Era gia' in MRBS: gli eventuali errori di regole non impediscono di lasciarla
      foreach ($occ['problems'] as &$p)
      {
        if ($p['level'] === ORARIO_ERROR)
        {
          $p['level'] = ORARIO_WARNING;
          $p['msg'] .= " (lezione gia' presente in MRBS, lasciata invariata)";
        }
      }
      unset($p);
    }
  }
  unset($occ);

  // Da eliminare
  foreach (array_keys($deletable) as $id)
  {
    $row = $existing[$id];
    $row['warning'] = '';
    if (trim((string)$row['modified_by']) !== '')
    {
      $row['warning'] = "modificata a mano da " . $row['modified_by'] . " dopo l'import precedente";
    }
    $plan['to_delete'][] = $row;
  }

  // Prenotazioni che restano e possono entrare in conflitto
  $blocking = array();
  $unchanged_ids = array();
  foreach ($plan['occurrences'] as $occ)
  {
    if ($occ['status'] === 'invariata')
    {
      $unchanged_ids[$occ['entry_id']] = true;
    }
  }
  foreach ($existing as $id => $row)
  {
    if (!isset($deletable[$id]) && !isset($unchanged_ids[$id]))
    {
      $blocking[$row['room_id']][] = $row;
    }
  }

  foreach ($plan['occurrences'] as &$occ)
  {
    if (($occ['status'] !== 'create') || !isset($occ['room_id']) || !isset($occ['start']) ||
        ($occ['end'] <= $occ['start']) || empty($blocking[$occ['room_id']]))
    {
      continue;
    }
    foreach ($blocking[$occ['room_id']] as $row)
    {
      if (($row['start_time'] < $occ['end']) && ($row['end_time'] > $occ['start']))
      {
        $who = ($row['create_by'] !== '') ? " di " . $row['create_by'] : '';
        $what = (str_contains($row['ical_uid'], $marker)) ? "lezione importata in corso" : "prenotazione";
        orario_problem($occ, ORARIO_ERROR, "conflitto con la $what '" . $row['name'] . "'$who (" .
                       orario_fmt_interval($row['start_time'], $row['end_time']) . ", id " . $row['id'] . ")");
        $occ['conflict_ids'][] = $row['id'];
      }
    }
  }
  unset($occ);
}


function orario_finalize_plan(array $plan) : array
{
  $counts = array('create' => 0, 'invariata' => 0, 'errore' => 0, 'duplicato' => 0, 'unito' => 0,
                  'warnings' => 0, 'errors' => 0);
  foreach ($plan['occurrences'] as &$occ)
  {
    if (in_array($occ['status'], array('create', 'invariata'), true) && orario_has_error($occ))
    {
      $occ['status'] = 'errore';
    }
    $counts[$occ['status']]++;
    foreach ($occ['problems'] as $p)
    {
      if ($p['level'] === ORARIO_ERROR) $counts['errors']++;
      if ($p['level'] === ORARIO_WARNING) $counts['warnings']++;
    }
    if (isset($occ['room_id']))
    {
      $r = $occ['room_id'];
      if (!isset($plan['rooms'][$r]))
      {
        $plan['rooms'][$r] = array('create' => 0, 'invariata' => 0, 'errore' => 0, 'duplicato' => 0, 'unito' => 0, 'delete' => 0);
      }
      $plan['rooms'][$r][$occ['status']]++;
    }
  }
  unset($occ);
  foreach ($plan['to_delete'] as $row)
  {
    $r = $row['room_id'];
    if (!isset($plan['rooms'][$r]))
    {
      $plan['rooms'][$r] = array('create' => 0, 'invariata' => 0, 'errore' => 0, 'duplicato' => 0, 'unito' => 0, 'delete' => 0);
    }
    $plan['rooms'][$r]['delete']++;
  }
  $counts['delete'] = count($plan['to_delete']);

  // Campanello d'allarme: in un'aula sparisce tutto l'orario precedente
  foreach ($plan['rooms'] as $r => $rc)
  {
    if (($rc['delete'] >= 10) && ($rc['invariata'] == 0))
    {
      $plan['file_problems'][] = "Nell'aula " . ($plan['room_names'][$r] ?? "id $r") . " verranno eliminate tutte le " . $rc['delete'] .
                                 " lezioni importate in precedenza e nessuna resta uguale: controlla che file e aula siano quelli giusti.";
    }
  }
  $plan['counts'] = $counts;
  $plan['unchanged'] = $counts['invariata'];

  // Impronta del piano: in conferma deve risultare identica
  $parts = array(json_encode($plan['options']));
  foreach ($plan['occurrences'] as $occ)
  {
    $parts[] = implode('|', array($occ['status'], $occ['room_id'], $occ['start'], $occ['end'], $occ['name'], md5($occ['description']), $occ['entry_id']));
  }
  $ids = array_column($plan['to_delete'], 'id');
  sort($ids);
  $parts[] = 'D' . implode(',', $ids);
  $parts[] = 'B' . implode('|', $plan['file_blocking']);
  $plan['fingerprint'] = hash('sha256', implode("\n", $parts));

  return $plan;
}


/* ---------------------------------------------------------------------------
 * Applicazione
 * ------------------------------------------------------------------------- */

// Le tabelle devono supportare le transazioni, altrimenti il rollback non funziona
function orario_check_transactional() : ?string
{
  global $dbsys;
  if ($dbsys !== 'mysql' && $dbsys !== 'mysqli')
  {
    return null;   // PostgreSQL: sempre transazionale
  }
  $bad = array();
  foreach (array('entry', 'repeat') as $t)
  {
    $sql = "SELECT ENGINE FROM information_schema.TABLES WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = ?";
    $res = db()->query($sql, array(_tbl($t)));
    $row = $res->next_row_keyed();
    if (!$row || (strtoupper((string)$row['ENGINE']) !== 'INNODB'))
    {
      $bad[] = _tbl($t) . ' (' . ($row['ENGINE'] ?? '?') . ')';
    }
  }
  return empty($bad) ? null : "Le tabelle " . implode(', ', $bad) . " non sono InnoDB: senza transazioni " .
                              "non posso garantire l'annullamento in caso di errore. Converti le tabelle in InnoDB.";
}


/*
 * Applica il piano.  $mode: 'tutto' = solo se non ci sono errori; 'valide' = salta le lezioni con errori.
 * Restituisce array('ok' => bool, 'message' => string, 'plan' => piano ricalcolato, 'created' => n, 'deleted' => n)
 */
function orario_apply(string $path, array $opt, string $expected_fingerprint, string $mode) : array
{
  $result = array('ok' => false, 'message' => '', 'plan' => null, 'created' => 0, 'deleted' => 0);

  $err = orario_check_transactional();
  if (isset($err))
  {
    $result['message'] = $err;
    return $result;
  }

  @set_time_limit(0);
  db()->begin();
  try
  {
    // Blocco: impedisce due importazioni contemporanee
    if (!db()->mutex_lock(_tbl('entry')))
    {
      throw new Exception("Un'altra operazione sta modificando le prenotazioni: riprova tra poco.");
    }

    $plan = orario_analyse($path, $opt);
    $result['plan'] = $plan;

    if ($plan['fingerprint'] !== $expected_fingerprint)
    {
      throw new Exception("Le prenotazioni in MRBS sono cambiate dopo l'anteprima (o sono cambiate le opzioni). " .
                          "Nessuna modifica effettuata: controlla la nuova anteprima qui sotto e conferma di nuovo.");
    }
    if (!empty($plan['file_blocking']))
    {
      throw new Exception("Il file ha problemi bloccanti: nessuna modifica effettuata.");
    }
    if (($mode === 'tutto') && ($plan['counts']['errore'] > 0))
    {
      throw new Exception("Ci sono " . $plan['counts']['errore'] . " lezioni con errori e hai scelto di importare " .
                          "solo se e' tutto corretto: nessuna modifica effettuata.");
    }

    $marker = orario_uid_marker();

    // 1. Elimina le lezioni importate in precedenza non piu' presenti nel file
    $repeat_ids = array();
    foreach (array_chunk($plan['to_delete'], 500) as $chunk)
    {
      $ids = array_column($chunk, 'id');
      foreach ($chunk as $row)
      {
        if (isset($row['repeat_id']))
        {
          $repeat_ids[$row['repeat_id']] = true;
        }
      }
      $placeholders = implode(',', array_fill(0, count($ids), '?'));
      $sql = "DELETE FROM " . _tbl('entry') . " WHERE id IN ($placeholders) AND ical_uid LIKE ?";
      $n = db()->command($sql, array_merge($ids, array('%' . $marker . '%')));
      if ($n !== count($ids))
      {
        throw new Exception("Eliminate $n prenotazioni invece di " . count($ids) . ": operazione annullata.");
      }
      $result['deleted'] += $n;
    }
    // Serie rimaste senza prenotazioni
    foreach (array_chunk(array_keys($repeat_ids), 500) as $chunk)
    {
      $placeholders = implode(',', array_fill(0, count($chunk), '?'));
      $sql = "DELETE FROM " . _tbl('repeat') . "
               WHERE id IN ($placeholders)
                 AND NOT EXISTS (SELECT 1 FROM " . _tbl('entry') . " E WHERE E.repeat_id = " . _tbl('repeat') . ".id)";
      db()->command($sql, $chunk);
    }

    // 2. Crea le nuove lezioni (inserimenti a blocchi per velocita')
    $mrbs_user = session()->getCurrentUser();
    $username = isset($mrbs_user) ? $mrbs_user->username : '';
    $columns = array('start_time', 'end_time', 'entry_type', 'repeat_id', 'room_id', 'create_by', 'modified_by',
                     'name', 'type', 'description', 'status', 'ical_uid', 'ical_sequence', 'ical_recur_id');
    $quoted = implode(', ', array_map(function($c) { return db()->quote($c); }, $columns));
    $row_placeholder = '(' . implode(', ', array_fill(0, count($columns), '?')) . ')';
    $batch = array();
    $flush = function() use (&$batch, &$result, $quoted, $row_placeholder, $columns) {
      if (empty($batch))
      {
        return;
      }
      $sql = "INSERT INTO " . _tbl('entry') . " ($quoted) VALUES " .
             implode(', ', array_fill(0, count($batch), $row_placeholder));
      $params = array();
      foreach ($batch as $row)
      {
        foreach ($columns as $c)
        {
          $params[] = $row[$c];
        }
      }
      $n = db()->command($sql, $params);
      if ($n !== count($batch))
      {
        throw new Exception("Inserite $n lezioni invece di " . count($batch) . ": operazione annullata.");
      }
      $result['created'] += $n;
      $batch = array();
    };

    foreach ($plan['occurrences'] as $occ)
    {
      if ($occ['status'] !== 'create')
      {
        continue;
      }
      if ($occ['end'] <= $occ['start'])
      {
        throw new Exception("Durata non valida per '" . $occ['name'] . "': operazione annullata.");
      }
      $uid = $occ['uid'];
      if (!str_contains($uid, $marker))
      {
        $uid .= '-' . $marker;   // serve per riconoscerla al prossimo import
      }
      $status = 0;
      if ($occ['private'])
      {
        $status |= STATUS_PRIVATE;
      }
      if ($occ['tentative'])
      {
        $status |= STATUS_TENTATIVE;
      }
      $batch[] = array(
        'start_time'    => $occ['start'],
        'end_time'      => $occ['end'],
        'entry_type'    => ENTRY_SINGLE,
        'repeat_id'     => null,
        'room_id'       => $occ['room_id'],
        'create_by'     => $username,
        'modified_by'   => '',
        'name'          => $occ['name'],
        'type'          => $plan['options']['type'],
        'description'   => $occ['description'],
        'status'        => $status,
        'ical_uid'      => utf8_substr($uid, 0, 255),
        'ical_sequence' => 0,
        'ical_recur_id' => $occ['recur_id'],
      );
      if (count($batch) >= 200)
      {
        $flush();
      }
    }
    $flush();

    db()->commit();
    db()->mutex_unlock(_tbl('entry'));
    $result['ok'] = true;
    $result['message'] = "Importazione completata.";
  }
  catch (\Throwable $e)
  {
    if (db()->inTransaction())
    {
      db()->rollback();
    }
    db()->mutex_unlock_all();
    $result['ok'] = false;
    $result['created'] = 0;
    $result['deleted'] = 0;
    if ($e instanceof DBException)
    {
      trigger_error($e->getMessage(), E_USER_WARNING);
      $first = strtok($e->getMessage(), "\n");
      $result['message'] = "Errore del database durante l'importazione ($first). Tutte le modifiche sono state annullate.";
    }
    else
    {
      $result['message'] = $e->getMessage();
    }
  }

  return $result;
}


/* ---------------------------------------------------------------------------
 * Report CSV
 * ------------------------------------------------------------------------- */

function orario_status_label(string $status) : string
{
  $labels = array(
    'create'    => 'da creare',
    'invariata' => 'invariata',
    'errore'    => 'NON importata (errore)',
    'duplicato' => 'duplicato ignorato',
    'unito'     => 'unita a compresenza',
  );
  return $labels[$status] ?? $status;
}


function orario_write_report(array $plan, array $rooms, string $path, ?array $applied = null) : void
{
  $fh = fopen($path, 'w');
  if ($fh === false)
  {
    return;
  }
  fwrite($fh, "\xEF\xBB\xBF");   // BOM per Excel
  $put = function(array $row) use ($fh) { fputcsv($fh, $row, ';', '"', '\\'); };

  if (isset($applied))
  {
    $put(array('Esito', $applied['ok'] ? 'importazione eseguita' : 'importazione NON eseguita', $applied['message']));
    $put(array());
  }
  $put(array('Riga file', 'Esito', 'Aula', 'Area', 'Giorno', 'Inizio', 'Fine', 'Orario nel file', 'Lezione', 'Aula nel file', 'Livello', 'Problema'));
  foreach ($plan['occurrences'] as $occ)
  {
    $room = isset($occ['room_id'], $rooms[$occ['room_id']]) ? $rooms[$occ['room_id']] : null;
    $common = array(
      $occ['line'],
      orario_status_label($occ['status']),
      $room['room_name'] ?? '',
      $room['area_name'] ?? '',
      isset($occ['start']) ? orario_fmt_date($occ['start']) : '',
      isset($occ['start']) ? orario_fmt_time($occ['start']) : '',
      isset($occ['end']) ? orario_fmt_time($occ['end']) : '',
      isset($occ['orig_start']) ? orario_fmt_time($occ['orig_start']) . '-' . orario_fmt_time($occ['orig_end']) : '',
      $occ['name'],
      $occ['location'],
    );
    if (empty($occ['problems']))
    {
      $put(array_merge($common, array('', '')));
    }
    foreach ($occ['problems'] as $p)
    {
      $put(array_merge($common, array($p['level'], $p['msg'])));
    }
  }
  foreach ($plan['to_delete'] as $row)
  {
    $room = $rooms[$row['room_id']] ?? null;
    $put(array('', 'da eliminare (non piu\' nel file)', $room['room_name'] ?? '', $room['area_name'] ?? '',
               orario_fmt_date($row['start_time']), orario_fmt_time($row['start_time']), orario_fmt_time($row['end_time']),
               '', $row['name'], '', ($row['warning'] !== '') ? ORARIO_WARNING : '', $row['warning'] . ' (id ' . $row['id'] . ')'));
  }
  fclose($fh);
}


/* ---------------------------------------------------------------------------
 * Sospensione delle lezioni (es. assemblee di istituto)
 *
 * Una sospensione e' array('date' => 'Y-m-d', 'from' => 'HH:MM', 'to' => 'HH:MM',
 * 'areas' => [id aree, vuoto = tutte], 'reason' => testo).  Le sospensioni sono salvate
 * nella tabella variables di MRBS: l'import dell'orario non ricrea le lezioni sospese.
 * ------------------------------------------------------------------------- */

function orario_get_suspensions() : array
{
  $json = orario_var_get('orario_sospensioni');
  $list = isset($json) ? json_decode($json, true) : null;
  return is_array($list) ? array_values($list) : array();
}


function orario_save_suspensions(array $list) : void
{
  usort($list, function($a, $b) { return [$a['date'], $a['from']] <=> [$b['date'], $b['from']]; });
  orario_var_set('orario_sospensioni', json_encode(array_values($list), JSON_UNESCAPED_UNICODE));
}


// Inizio e fine (timestamp) di una sospensione
function orario_suspension_bounds(array $susp) : array
{
  $tz = new DateTimeZone(date_default_timezone_get());
  $from = DateTimeImmutable::createFromFormat('!Y-m-d H:i', $susp['date'] . ' ' . $susp['from'], $tz);
  $to = DateTimeImmutable::createFromFormat('!Y-m-d H:i', $susp['date'] . ' ' . $susp['to'], $tz);
  return array($from->getTimestamp(), $to->getTimestamp());
}


// La lezione cade interamente in una sospensione?  (le lezioni a cavallo non si toccano)
function orario_is_suspended(int $start, int $end, int $area_id, array $suspensions) : bool
{
  foreach ($suspensions as $susp)
  {
    if (!empty($susp['areas']) && !in_array($area_id, $susp['areas'], true))
    {
      continue;
    }
    list($from, $to) = orario_suspension_bounds($susp);
    if (($start >= $from) && ($end <= $to))
    {
      return true;
    }
  }
  return false;
}


// Controlla e normalizza i dati di una sospensione inseriti nel modulo
function orario_validate_suspension(string $date, string $from, string $to, array $areas, string $reason, array &$errors) : array
{
  $d = DateTimeImmutable::createFromFormat('!Y-m-d', $date);
  if (($d === false) || ($d->format('Y-m-d') !== $date))
  {
    $errors[] = "Data non valida.";
  }
  elseif ($date < date('Y-m-d'))
  {
    $errors[] = "La data e' nel passato.";
  }
  foreach (array('from' => $from, 'to' => $to) as $k => $v)
  {
    if (!preg_match('/^([01]\d|2[0-3]):[0-5]\d$/', $v))
    {
      $errors[] = "Orario non valido: '$v' (usa HH:MM).";
    }
  }
  if (empty($errors) && ($from >= $to))
  {
    $errors[] = "L'orario di fine deve essere successivo a quello di inizio.";
  }
  $areas = array_values(array_unique(array_map('intval', $areas)));
  return array('date' => $date, 'from' => $from, 'to' => $to, 'areas' => $areas,
               'reason' => utf8_substr(trim($reason), 0, 200));
}


/*
 * Prenotazioni interessate da una sospensione:
 *   delete  - lezioni importate interamente nella fascia (verranno eliminate)
 *   partial - lezioni importate a cavallo dell'inizio o della fine (NON eliminate)
 *   manual  - prenotazioni fatte a mano nella fascia (NON eliminate)
 */
function orario_suspension_candidates(array $susp) : array
{
  list($from, $to) = orario_suspension_bounds($susp);
  $marker = orario_uid_marker();
  $sql = "SELECT E.id, E.room_id, E.start_time, E.end_time, E.name, E.create_by, E.modified_by, E.ical_uid,
                 E.repeat_id, R.room_name, R.area_id, A.area_name
            FROM " . _tbl('entry') . " E, " . _tbl('room') . " R, " . _tbl('area') . " A
           WHERE E.room_id = R.id AND R.area_id = A.id
             AND E.start_time < ? AND E.end_time > ?
        ORDER BY A.sort_key, A.area_name, R.sort_key, R.room_name, E.start_time";
  $res = db()->query($sql, array($to, $from));
  $out = array('delete' => array(), 'partial' => array(), 'manual' => array());
  while (false !== ($row = $res->next_row_keyed()))
  {
    foreach (array('id', 'room_id', 'start_time', 'end_time', 'area_id') as $k)
    {
      $row[$k] = (int) $row[$k];
    }
    if (!empty($susp['areas']) && !in_array($row['area_id'], $susp['areas'], true))
    {
      continue;
    }
    if (($marker === '') || !str_contains((string)$row['ical_uid'], $marker))
    {
      $out['manual'][] = $row;
    }
    elseif (($row['start_time'] >= $from) && ($row['end_time'] <= $to))
    {
      $out['delete'][] = $row;
    }
    else
    {
      $out['partial'][] = $row;
    }
  }
  return $out;
}


function orario_suspension_fingerprint(array $susp, array $candidates) : string
{
  $ids = array_column($candidates['delete'], 'id');
  sort($ids);
  return hash('sha256', json_encode($susp) . '|' . implode(',', $ids));
}


/*
 * Elimina le lezioni importate della sospensione e la memorizza, tutto in una transazione.
 * Se nel frattempo le prenotazioni sono cambiate rispetto all'anteprima non fa nulla.
 */
function orario_apply_suspension(array $susp, string $expected_fingerprint) : array
{
  $result = array('ok' => false, 'message' => '', 'deleted' => 0, 'candidates' => null);
  $err = orario_check_transactional();
  if (isset($err))
  {
    $result['message'] = $err;
    return $result;
  }
  db()->begin();
  try
  {
    if (!db()->mutex_lock(_tbl('entry')))
    {
      throw new Exception("Un'altra operazione sta modificando le prenotazioni: riprova tra poco.");
    }
    $candidates = orario_suspension_candidates($susp);
    $result['candidates'] = $candidates;
    if (orario_suspension_fingerprint($susp, $candidates) !== $expected_fingerprint)
    {
      throw new Exception("Le prenotazioni sono cambiate dopo l'anteprima: nessuna modifica effettuata. Controlla la nuova anteprima e conferma di nuovo.");
    }
    $marker = orario_uid_marker();
    $repeat_ids = array();
    foreach (array_chunk($candidates['delete'], 500) as $chunk)
    {
      $ids = array_column($chunk, 'id');
      foreach ($chunk as $row)
      {
        if (isset($row['repeat_id']))
        {
          $repeat_ids[(int)$row['repeat_id']] = true;
        }
      }
      $placeholders = implode(',', array_fill(0, count($ids), '?'));
      $n = db()->command("DELETE FROM " . _tbl('entry') . " WHERE id IN ($placeholders) AND ical_uid LIKE ?",
                         array_merge($ids, array('%' . $marker . '%')));
      if ($n !== count($ids))
      {
        throw new Exception("Eliminate $n prenotazioni invece di " . count($ids) . ": operazione annullata.");
      }
      $result['deleted'] += $n;
    }
    foreach (array_chunk(array_keys($repeat_ids), 500) as $chunk)
    {
      $placeholders = implode(',', array_fill(0, count($chunk), '?'));
      db()->command("DELETE FROM " . _tbl('repeat') . " WHERE id IN ($placeholders)
                       AND NOT EXISTS (SELECT 1 FROM " . _tbl('entry') . " E WHERE E.repeat_id = " . _tbl('repeat') . ".id)", $chunk);
    }

    // Memorizza la sospensione (sostituisce un'eventuale sospensione identica gia' presente)
    $list = array_filter(orario_get_suspensions(), function($x) use ($susp) {
      return !(($x['date'] === $susp['date']) && ($x['from'] === $susp['from']) && ($x['to'] === $susp['to']) &&
               ($x['areas'] == $susp['areas']));
    });
    $list[] = $susp;
    orario_save_suspensions($list);

    db()->commit();
    db()->mutex_unlock(_tbl('entry'));
    $result['ok'] = true;
    $result['message'] = "Sospensione registrata.";
  }
  catch (\Throwable $e)
  {
    if (db()->inTransaction())
    {
      db()->rollback();
    }
    db()->mutex_unlock_all();
    $result['deleted'] = 0;
    $result['message'] = ($e instanceof DBException) ? "Errore del database: tutte le modifiche sono state annullate." : $e->getMessage();
    if ($e instanceof DBException)
    {
      trigger_error($e->getMessage(), E_USER_WARNING);
    }
  }
  return $result;
}

