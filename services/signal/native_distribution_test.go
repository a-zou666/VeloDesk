package main

import (
	"net/http/httptest"
	"testing"
)

func TestNativeDistributionExcludesBrowserResources(t *testing.T) {
	for _, file := range []string{"desktop/index.html", "desktop/app.js", "desktop/experience.js", "desktop/style.css"} {
		if _, err := desktopFiles.ReadFile(file); err == nil {
			t.Fatalf("browser resource embedded: %s", file)
		}
	}
	if _, err := desktopFiles.ReadFile("desktop/quality-tiers.json"); err != nil {
		t.Fatal(err)
	}
	d := &desktopBridge{origin: "http://127.0.0.1:45678"}
	for _, path := range []string{"/", "/index.html", "/app.js", "/experience.js"} {
		request := httptest.NewRequest("GET", d.origin+path, nil)
		response := httptest.NewRecorder()
		d.handler().ServeHTTP(response, request)
		if response.Code != 404 {
			t.Fatalf("browser route %s = %d", path, response.Code)
		}
	}
}
