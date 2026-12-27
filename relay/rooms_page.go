// SPDX-License-Identifier: MIT

package relay

// The room page: /rooms (HTML, no scripts) and /rooms.json. Both are made from
// one snapshot that is at most roomsSnapshotAge old, so that many visitors cost
// no more than one. Everything a room says about itself comes from strangers:
// it is only ever text here, escaped by html/template.

import (
	"bytes"
	"crypto/sha256"
	"encoding/base64"
	"encoding/json"
	"html/template"
	"net/http"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"
)

const (
	roomsSnapshotAge = 2 * time.Second
	roomsPageMax     = 500 // rooms in one answer
	roomsRefreshS    = 10
)

// listedRoom is one room of the page. It is what /rooms.json says.
type listedRoom struct {
	Code       string `json:"code"`
	Game       string `json:"game"`
	Players    int    `json:"players"`
	MaxPlayers int    `json:"max_players,omitempty"`
	Full       bool   `json:"full"`
	Info       string `json:"info,omitempty"`
	JoinURL    string `json:"join_url,omitempty"`
	AgeS       int64  `json:"age_s"`

	created time.Time
}

// listCache holds the snapshot. rooms is replaced, never changed.
type listCache struct {
	mu    sync.Mutex
	built time.Time
	rooms []listedRoom // every listed room, in the page's order
}

// listedRooms returns the snapshot, making a new one if it is too old.
func (h *Hub) listedRooms(now time.Time) []listedRoom {
	h.list.mu.Lock()
	defer h.list.mu.Unlock()
	if h.list.built.IsZero() || now.Sub(h.list.built) >= roomsSnapshotAge || now.Before(h.list.built) {
		h.list.rooms = h.collectRooms(now)
		h.list.built = now
	}
	return h.list.rooms
}

func (h *Hub) collectRooms(now time.Time) []listedRoom {
	rooms := []listedRoom{} // never nil: the JSON says [], not null
	func() {
		h.mu.RLock()
		defer h.mu.RUnlock()
		for _, rm := range h.rooms {
			l := rm.listing
			if l == nil || !l.listed {
				continue
			}
			r := listedRoom{Code: rm.code, Game: l.game, Players: rm.n, MaxPlayers: int(l.maxPlayers),
				Info: l.info, created: rm.created, AgeS: int64(now.Sub(rm.created) / time.Second)}
			if l.hostAway && rm.members[1] != nil {
				r.Players--
			}
			r.Full = rm.freeOctet() == 0 || r.MaxPlayers > 0 && r.Players >= r.MaxPlayers
			if l.link != "" && !r.Full { // a full room has no link
				r.JoinURL = strings.Replace(l.link, codeMark, rm.code, 1)
			}
			rooms = append(rooms, r)
		}
	}()
	// The most players first, then the newest.
	sort.Slice(rooms, func(i, j int) bool {
		a, b := &rooms[i], &rooms[j]
		if a.Players != b.Players {
			return a.Players > b.Players
		}
		if !a.created.Equal(b.created) {
			return a.created.After(b.created)
		}
		return a.Code < b.Code
	})
	return rooms
}

// selectRooms keeps one game's rooms (any case; "" keeps all), at most
// roomsPageMax of them.
func selectRooms(all []listedRoom, game string) []listedRoom {
	out := []listedRoom{}
	for _, r := range all {
		if len(out) == roomsPageMax {
			break
		}
		if game == "" || strings.EqualFold(r.Game, game) {
			out = append(out, r)
		}
	}
	return out
}

// roomsRequest does what both forms of the page share: the method, the
// address's rate limit and the headers. It returns the rooms to show.
func (s *Server) roomsRequest(w http.ResponseWriter, r *http.Request) ([]listedRoom, string, bool) {
	h := s.hub
	hdr := w.Header()
	hdr.Set("X-Content-Type-Options", "nosniff")
	hdr.Set("Referrer-Policy", "no-referrer")
	// With the snapshot's age this keeps a proxy's copy at most 3 s behind.
	hdr.Set("Cache-Control", "public, max-age=1")
	if r.Method != http.MethodGet && r.Method != http.MethodHead {
		hdr.Set("Allow", "GET, HEAD")
		hdr.Set("Cache-Control", "no-store")
		http.Error(w, "GET or HEAD only", http.StatusMethodNotAllowed)
		return nil, "", false
	}
	now := h.now()
	if !h.ips.allowPage(s.clientIP(r), now) {
		h.stats.roomsPageRefused.Add(1)
		hdr.Set("Cache-Control", "no-store")
		wait := int(1/s.cfg.RoomsPerSec) + 1
		hdr.Set("Retry-After", strconv.Itoa(wait))
		http.Error(w, "too many requests", http.StatusTooManyRequests)
		return nil, "", false
	}
	game := r.URL.Query().Get("game")
	return selectRooms(h.listedRooms(now), game), game, true
}

func (s *Server) serveRoomsJSON(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Access-Control-Allow-Origin", "*")
	rooms, _, ok := s.roomsRequest(w, r)
	if !ok {
		return
	}
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	_ = json.NewEncoder(w).Encode(struct {
		Rooms []listedRoom `json:"rooms"`
	}{rooms})
}

// No comments in here: html/template drops them, and the policy's hash is of
// this text.
const roomsCSS = `
:root{color-scheme:light dark;--bg:#f6f7f9;--card:#fff;--text:#1a1d21;--dim:#5c6570;--line:#dfe3e8;--accent:#1f5fd0;--on-accent:#fff}
@media (prefers-color-scheme:dark){:root{--bg:#121417;--card:#1b1e23;--text:#e8eaed;--dim:#9aa3ad;--line:#2f343b;--accent:#8ab4f8;--on-accent:#0d1b33}}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--text);font:16px/1.45 system-ui,-apple-system,"Segoe UI",Roboto,sans-serif}
main{max-width:60rem;margin:0 auto;padding:1.5rem 1rem}
h1{font-size:1.4rem;margin:0 0 .25rem}
p{margin:.25rem 0 1rem;color:var(--dim)}
a{color:var(--accent)}
table{width:100%;border-collapse:collapse;background:var(--card);border:1px solid var(--line)}
th,td{padding:.6rem .75rem;text-align:left;vertical-align:top;border-bottom:1px solid var(--line)}
th{font-size:.8rem;font-weight:600;color:var(--dim)}
.game{overflow-wrap:break-word}
.info{overflow-wrap:anywhere}
.n,.join{white-space:nowrap}
.n{font-variant-numeric:tabular-nums}
.code{font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace;letter-spacing:.08em;white-space:nowrap}
.join a{display:inline-block;padding:.2rem .9rem;border-radius:.4rem;background:var(--accent);color:var(--on-accent);font-weight:600;text-decoration:none}
.full{color:var(--dim);font-weight:600}
@media (max-width:40rem){
table,tbody{display:block;background:none;border:0}
thead{display:none}
tr{display:grid;grid-template-columns:1fr auto;column-gap:.75rem;background:var(--card);border:1px solid var(--line);border-radius:.6rem;margin-bottom:.75rem;padding:.75rem}
td{display:block;border:0;padding:.1rem 0;min-width:0}
.game{grid-column:1;grid-row:1;font-weight:600}
.n{grid-column:2;grid-row:1;text-align:right}
.n::after{content:" players";color:var(--dim)}
.n.one::after{content:" player"}
.info{grid-column:1/-1;grid-row:2}
.code{grid-column:1;grid-row:3;align-self:center;color:var(--dim)}
.join{grid-column:2;grid-row:3;text-align:right}
}
`

// roomsCSP allows the page's own style sheet, by its hash, and the empty icon
// it names (without one a browser asks for /favicon.ico, is refused, and says so
// in its console). Nothing else.
var roomsCSP = func() string {
	sum := sha256.Sum256([]byte(roomsCSS))
	return "default-src 'none'; style-src 'sha256-" + base64.StdEncoding.EncodeToString(sum[:]) +
		"'; img-src data:; base-uri 'none'; form-action 'none'; frame-ancestors 'none'"
}()

var roomsTemplate = template.Must(template.New("rooms").Parse(`<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta http-equiv="refresh" content="{{.Refresh}}">
<meta name="robots" content="noindex, nofollow">
<link rel="icon" href="data:,">
<title>{{if .Game}}{{.Game}}: {{end}}Games on this relay</title>
<style>` + roomsCSS + `</style>
</head>
<body>
<main>
<h1>Games on this relay</h1>
{{if .Filtered}}<p>{{if .Game}}Only <bdi>{{.Game}}</bdi>.{{else}}No game has such a name.{{end}} <a href="rooms">All games</a></p>
{{end}}{{if .Rooms}}<table>
<thead><tr><th scope="col">Game</th><th scope="col">Players</th><th scope="col">Info</th><th scope="col">Code</th><th scope="col"></th></tr></thead>
<tbody>
{{range .Rooms}}<tr><td class="game"><bdi>{{.Game}}</bdi></td><td class="n{{if and (eq .Players 1) (not .MaxPlayers)}} one{{end}}">{{.Players}}{{if .MaxPlayers}} / {{.MaxPlayers}}{{end}}</td><td class="info"><bdi dir="auto">{{.Info}}</bdi></td><td class="code">{{.Code}}</td><td class="join">{{if .Full}}<span class="full">Full</span>{{else if .Href}}<a {{.Href}} rel="noopener noreferrer nofollow ugc">Join</a>{{end}}</td></tr>
{{end}}</tbody>
</table>
{{else}}<p>No games are listed{{if .Filtered}} under that name{{end}} right now.</p>
{{end}}<p>This page refreshes itself every {{.Refresh}} seconds. The names and texts are written by the players.</p>
</main>
</body>
</html>
`))

type roomsRow struct {
	listedRoom
	// Href is the link's whole attribute. html/template would percent-encode
	// parts of a URL it is given ('(', ')', a lone '%'), and the link must be
	// exactly the one that was checked: see hrefAttr.
	Href template.HTMLAttr
}

// hrefAttr writes a checked link as an attribute. checkLink has made sure that
// it is http or https to a site of the operator's, in printable ASCII without
// quotes; escaping it keeps '&' from being read as a character reference.
func hrefAttr(link string) template.HTMLAttr {
	if link == "" {
		return ""
	}
	return template.HTMLAttr(`href="` + template.HTMLEscapeString(link) + `"`)
}

func (s *Server) serveRooms(w http.ResponseWriter, r *http.Request) {
	rooms, game, ok := s.roomsRequest(w, r)
	if !ok {
		return
	}
	data := struct {
		Refresh  int
		Filtered bool
		Game     string // the filter, if it can be a game's name
		Rooms    []roomsRow
	}{Refresh: roomsRefreshS, Filtered: game != ""}
	if validGameName([]byte(game)) { // anything else in the address is not shown
		data.Game = game
		if len(rooms) > 0 {
			data.Game = rooms[0].Game // as the games spell it
		}
	}
	for _, room := range rooms {
		data.Rooms = append(data.Rooms, roomsRow{room, hrefAttr(room.JoinURL)})
	}
	var b bytes.Buffer
	if err := roomsTemplate.Execute(&b, data); err != nil {
		s.cfg.Logf("rooms page: %v", err)
		http.Error(w, "internal error", http.StatusInternalServerError)
		return
	}
	w.Header().Set("Content-Type", "text/html; charset=utf-8")
	w.Header().Set("Content-Security-Policy", roomsCSP)
	_, _ = w.Write(b.Bytes())
}
