package main

import (
	"bufio"
	"encoding/json"
	"flag"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"sort"
	"strings"
	"time"
)

const repoRoot = "/home/lecaseus/selfhosted/www"
const postsDir = repoRoot + "/content/posts"
const notesContentDir = repoRoot + "/content/notes"
const notesJSONPath = postsDir + "/notes.json"

var allowedLevels = map[string]bool{
	"info": true,
	"warn": true,
	"note": true,
	// NOTE: add a new level here, then add a matching .entry-row .lvl[data-lvl="..."] rule in styles.css as needed
}

type noteEntry struct {
	Id   int      `json:"id"`
	Ts   string   `json:"ts"`
	Lvl  string   `json:"lvl"`
	Msg  string   `json:"msg"`
	Tags []string `json:"tags"`
}

var (
	nonAlnumSpace = regexp.MustCompile(`[^a-z0-9\s]`)
	whitespace    = regexp.MustCompile(`\s+`)
	extraDashes   = regexp.MustCompile(`-+`)
	singleQuote   = regexp.MustCompile(`'`)
)

func main() {
	if len(os.Args) < 2 {
		usage()
		os.Exit(1)
	}

	var err error
	switch os.Args[1] {
	case "publish":
		if len(os.Args) != 3 {
			usage()
			os.Exit(1)
		}
		err = run(os.Args[2])
	case "note":
		err = runNote(os.Args[2:])
	default:
		usage()
		os.Exit(1)
	}

	if err != nil {
		fmt.Fprintln(os.Stderr, "error:", err)
		os.Exit(1)
	}
}

func usage() {
	fmt.Fprintln(os.Stderr, "usage:")
	fmt.Fprintln(os.Stderr, "  publish publish <path-to-md-file-in-posts-dir>")
	fmt.Fprintln(os.Stderr, "  publish note --lvl=<level> [--tags=a,b] <message>")
}

func runNote(args []string) error {
	fs := flag.NewFlagSet("note", flag.ExitOnError)
	lvl := fs.String("lvl", "note", "note level — must match a styled level")
	tagsRaw := fs.String("tags", "", "comma-separated tags")
	if err := fs.Parse(args); err != nil {
		return err
	}

	message := strings.TrimSpace(strings.Join(fs.Args(), " "))
	if message == "" {
		return fmt.Errorf("message can't be empty")
	}

	if !allowedLevels[*lvl] {
		return fmt.Errorf("lvl %q not recognized — allowed: %s", *lvl, strings.Join(allowedLevelNames(), ", "))
	}

	note := noteEntry{
		Ts:   time.Now().Format("2006-01-02 15:04"),
		Lvl:  *lvl,
		Msg:  message,
		Tags: splitTags(*tagsRaw),
	}

	return prependNote(note)
}

func allowedLevelNames() []string {
	names := make([]string, 0, len(allowedLevels))
	for name := range allowedLevels {
		names = append(names, name)
	}
	sort.Strings(names)
	return names
}

func prependNote(note noteEntry) error {
	raw, err := os.ReadFile(notesJSONPath)
	if err != nil {
		return fmt.Errorf("reading %s: %w", notesJSONPath, err)
	}

	var notes []noteEntry
	if err := json.Unmarshal(raw, &notes); err != nil {
		return fmt.Errorf("parsing %s: %w", notesJSONPath, err)
	}

	notes, newId := backfillIds(notes)
	note.Id = newId
	notes = append([]noteEntry{note}, notes...)

	if err := syncNoteFiles(notes); err != nil {
		return fmt.Errorf("syncing note pages: %w", err)
	}

	out, err := json.MarshalIndent(notes, "", "  ")
	if err != nil {
		return fmt.Errorf("encoding notes: %w", err)
	}
	out = append(out, '\n')

	if err := writeAtomic(notesJSONPath, string(out)); err != nil {
		return fmt.Errorf("writing %s: %w", notesJSONPath, err)
	}

	if err := runHugoBuild(); err != nil {
		return err
	}

	fmt.Printf("note added\n  id: %d\n  lvl: %s\n  ts: %s\n  permalink: /notes/%d/\n", note.Id, note.Lvl, note.Ts, note.Id)
	return nil
}

// backfillIds assigns ids to any legacy notes missing one (oldest gets the
// lowest id, since notes are stored newest-first from repeated prepending),
// and returns the id the caller should use for the new note being added.
func backfillIds(notes []noteEntry) ([]noteEntry, int) {
	maxId := 0
	for _, n := range notes {
		if n.Id > maxId {
			maxId = n.Id
		}
	}
	for i := len(notes) - 1; i >= 0; i-- {
		if notes[i].Id == 0 {
			maxId++
			notes[i].Id = maxId
		}
	}
	return notes, maxId + 1
}

func syncNoteFiles(notes []noteEntry) error {
	if err := os.MkdirAll(notesContentDir, 0755); err != nil {
		return fmt.Errorf("creating %s: %w", notesContentDir, err)
	}
	for _, n := range notes {
		if err := writeNoteFile(n); err != nil {
			return fmt.Errorf("writing note file for id %d: %w", n.Id, err)
		}
	}
	return nil
}

func writeNoteFile(note noteEntry) error {
	frontmatter, err := buildNoteFrontmatter(note)
	if err != nil {
		return err
	}
	content := frontmatter + note.Msg + "\n"
	path := filepath.Join(notesContentDir, fmt.Sprintf("%d.md", note.Id))
	return writeAtomic(path, content)
}

func buildNoteFrontmatter(note noteEntry) (string, error) {
	published, err := time.ParseInLocation("2006-01-02 15:04", note.Ts, time.Local)
	if err != nil {
		return "", fmt.Errorf("parsing ts %q: %w", note.Ts, err)
	}

	var b strings.Builder
	b.WriteString("---\n")
	fmt.Fprintf(&b, "id: %d\n", note.Id)
	fmt.Fprintf(&b, "slug: %d\n", note.Id)
	fmt.Fprintf(&b, "title: '%s'\n", yamlSingleQuoteEscape(deriveTitle(note.Msg)))
	fmt.Fprintf(&b, "date: '%s'\n", published.Format("2006-01-02T15:04:05-07:00"))
	fmt.Fprintf(&b, "lvl: %s\n", note.Lvl)
	b.WriteString("classification: NOTE\n")
	b.WriteString("tags:\n")
	for _, tag := range note.Tags {
		fmt.Fprintf(&b, "- %s\n", tag)
	}
	b.WriteString("---\n\n")
	return b.String(), nil
}

func deriveTitle(msg string) string {
	const maxRunes = 60
	trimmed := strings.TrimSpace(msg)
	runes := []rune(trimmed)
	if len(runes) <= maxRunes {
		return trimmed
	}
	cut := string(runes[:maxRunes])
	if idx := strings.LastIndex(cut, " "); idx > 0 {
		cut = cut[:idx]
	}
	return cut + "…"
}

func runHugoBuild() error {
	cmd := exec.Command("hugo", "build")
	cmd.Dir = repoRoot
	output, err := cmd.CombinedOutput()
	if len(output) > 0 {
		fmt.Print(string(output))
	}
	if err != nil {
		return fmt.Errorf("hugo build failed: %w", err)
	}
	return nil
}

func run(inputPath string) error {
	absPath, err := filepath.Abs(inputPath)
	if err != nil {
		return fmt.Errorf("resolving path: %w", err)
	}

	if filepath.Dir(absPath) != postsDir {
		return fmt.Errorf("%s is not directly inside %s", absPath, postsDir)
	}

	if filepath.Ext(absPath) != ".md" {
		return fmt.Errorf("%s is not a .md file", absPath)
	}

	if _, err := os.Stat(absPath); err != nil {
		return fmt.Errorf("file not found: %w", err)
	}

	title := strings.TrimSuffix(filepath.Base(absPath), ".md")
	slug := slugify(title)
	newPath := filepath.Join(postsDir, slug+".md")

	if newPath != absPath {
		if _, err := os.Stat(newPath); err == nil {
			return fmt.Errorf("slug %q already exists at %s — rename the file or resolve the collision", slug, newPath)
		}
	}

	summary := prompt("summary: ")
	tags := splitTags(prompt("tags (comma-separated): "))

	body, err := os.ReadFile(absPath)
	if err != nil {
		return fmt.Errorf("reading %s: %w", absPath, err)
	}

	date := time.Now().Format("2006-01-02T15:04:05-07:00")
	frontmatter := buildFrontmatter(title, slug, date, summary, tags)
	content := frontmatter + string(body)

	if err := writeAtomic(newPath, content); err != nil {
		return fmt.Errorf("writing %s: %w", newPath, err)
	}

	if newPath != absPath {
		if err := os.Remove(absPath); err != nil {
			return fmt.Errorf("wrote %s, but removing the old file %s failed: %w", newPath, absPath, err)
		}
	}

	if err := runHugoBuild(); err != nil {
		return err
	}

	fmt.Printf("published %q\n  slug: %s\n  file: %s\n  date: %s\n", title, slug, newPath, date)
	return nil
}

func slugify(title string) string {
	lower := strings.ToLower(title)
	stripped := nonAlnumSpace.ReplaceAllString(lower, "")
	dashed := whitespace.ReplaceAllString(stripped, "-")
	collapsed := extraDashes.ReplaceAllString(dashed, "-")
	return strings.Trim(collapsed, "-")
}

func buildFrontmatter(title, slug, date, summary string, tags []string) string {
	var b strings.Builder
	b.WriteString("---\n")
	fmt.Fprintf(&b, "title: %s\n", title)
	fmt.Fprintf(&b, "date: '%s'\n", date)
	fmt.Fprintf(&b, "slug: %s\n", slug)
	fmt.Fprintf(&b, "summary: '%s'\n", yamlSingleQuoteEscape(summary))
	b.WriteString("tags:\n")
	for _, tag := range tags {
		fmt.Fprintf(&b, "- %s\n", tag)
	}
	b.WriteString("---\n\n")
	return b.String()
}

func yamlSingleQuoteEscape(value string) string {
	return singleQuote.ReplaceAllString(value, "''")
}

func prompt(label string) string {
	fmt.Print(label)
	scanner := bufio.NewScanner(os.Stdin)
	scanner.Scan()
	return strings.TrimSpace(scanner.Text())
}

func splitTags(raw string) []string {
	if raw == "" {
		return []string{}
	}
	parts := strings.Split(raw, ",")
	tags := make([]string, 0, len(parts))
	for _, p := range parts {
		trimmed := strings.TrimSpace(p)
		if trimmed != "" {
			tags = append(tags, trimmed)
		}
	}
	return tags
}

func writeAtomic(path, content string) error {
	tmpPath := path + ".tmp"
	if err := os.WriteFile(tmpPath, []byte(content), 0644); err != nil {
		return err
	}
	return os.Rename(tmpPath, path)
}
