package main

import (
	"encoding/json"
	"os"
	"path/filepath"
	"testing"
)

func TestWebPayloadMergesOverridesAndFps(t *testing.T) {
	d := newSettingsDaemon(t)
	cache := t.TempDir()
	d.cfg.Paths.Cache = cache
	d.store = openStore(cache)
	d.workshop = newWorkshopLib(d)
	root := t.TempDir()
	if err := d.persistSetting("paths.steamWorkshop", root); err != nil {
		t.Fatal(err)
	}
	if err := d.persistSetting("weRender.fps", 60); err != nil {
		t.Fatal(err)
	}
	const id = "3388459280"
	dir := filepath.Join(root, id)
	writeWEProject(t, dir, map[string]interface{}{
		"type": "web", "file": "index.html", "title": "Matrix Rain",
		"general": map[string]interface{}{"properties": map[string]interface{}{
			"color": map[string]interface{}{"type": "color", "value": "0 1 0"},
			"speed": map[string]interface{}{"type": "slider", "value": 30},
			"font":  map[string]interface{}{"type": "textinput", "value": "monospace"},
		}},
	})
	touch(t, filepath.Join(dir, "index.html"))
	d.workshop.props.setValue(id, "color", "1 0 0")
	d.workshop.props.setValue(id, "font", "serif")

	var payload struct {
		Properties map[string]map[string]interface{} `json:"properties"`
		General    map[string]interface{}            `json:"general"`
	}
	if err := json.Unmarshal([]byte(d.webPayloadJSON(id, dir)), &payload); err != nil {
		t.Fatalf("payload json: %v", err)
	}
	if got := payload.Properties["color"]["value"]; got != "1 0 0" {
		t.Fatalf("color override = %v", got)
	}
	if got := payload.Properties["speed"]["value"]; got != float64(30) {
		t.Fatalf("speed default = %v", got)
	}
	if got := payload.Properties["font"]["value"]; got != "serif" {
		t.Fatalf("font override = %v", got)
	}
	if got := payload.General["fps"]; got != float64(60) {
		t.Fatalf("general fps = %v", got)
	}
	u, err := webURL(dir, "index.html")
	if err != nil || u == "" {
		t.Fatalf("webURL = %q, %v", u, err)
	}
	if _, err := os.Stat(dir); err != nil {
		t.Fatal(err)
	}
}
