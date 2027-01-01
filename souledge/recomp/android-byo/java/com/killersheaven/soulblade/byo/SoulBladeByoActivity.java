package com.killersheaven.soulblade.byo;

import android.app.Activity;
import android.content.Intent;
import android.content.SharedPreferences;
import android.database.Cursor;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.provider.DocumentsContract;
import org.libsdl.app.SDLActivity;
import java.util.*;

public class SoulBladeByoActivity extends SDLActivity {
    private static final int CHOOSE_FOLDER = 7601;
    private static final String KEY = "game_tree";
    private static final String PREFIX = "kh-saf:/";
    private volatile int folderResult = 0;
    private final TreeMap<String, Uri> files = new TreeMap<>(String.CASE_INSENSITIVE_ORDER);
    private SharedPreferences prefs() { return getSharedPreferences("kh_storage", MODE_PRIVATE); }
    @Override protected String[] getLibraries() { return new String[] {"SDL2","tcc","main"}; }

    public void chooseGameFolder() {
        folderResult=0;
        runOnUiThread(() -> {
            try {
                Intent i=new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
                i.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION);
                startActivityForResult(i, CHOOSE_FOLDER);
            } catch (RuntimeException e) { folderResult=-1; }
        });
    }
    public int getFolderResult() { return folderResult; }
    public void useDefaultFolder() {
        String old=prefs().getString(KEY,null);
        prefs().edit().remove(KEY).commit();
        if(old!=null) try { getContentResolver().releasePersistableUriPermission(Uri.parse(old), Intent.FLAG_GRANT_READ_URI_PERMISSION); } catch(RuntimeException ignored){}
    }
    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request,result,data);
        if(request!=CHOOSE_FOLDER) return;
        if(result!=Activity.RESULT_OK || data==null || data.getData()==null) { folderResult=-1; return; }
        Uri tree=data.getData();
        // Local Android storage only: no cloud document-provider downloads.
        if(!"com.android.externalstorage.documents".equals(tree.getAuthority()) ||
           (data.getFlags() & Intent.FLAG_GRANT_READ_URI_PERMISSION)==0) { folderResult=-2; return; }
        String old=prefs().getString(KEY,null);
        try {
            getContentResolver().takePersistableUriPermission(tree,Intent.FLAG_GRANT_READ_URI_PERMISSION);
            if(!prefs().edit().putString(KEY,tree.toString()).commit()) { folderResult=-2; return; }
            if(old!=null && !old.equals(tree.toString())) try {
                getContentResolver().releasePersistableUriPermission(Uri.parse(old),Intent.FLAG_GRANT_READ_URI_PERMISSION);
            } catch(RuntimeException ignored){}
            folderResult=1;
        } catch(RuntimeException e) { folderResult=-2; }
    }
    private static boolean eligible(String name) {
        String s=name.toLowerCase(Locale.ROOT);
        return s.endsWith(".bin") || s.endsWith(".img") || s.equals("souledge_v2_so4.exe") ||
               s.equals("so1wave.8k") || s.equals("so1sprog.6d") || s.equals("so1sprogc.6d");
    }
    private static boolean safeName(String n) {
        return n!=null && !n.isEmpty() && !n.startsWith(".") && n.indexOf('/')<0 &&
               n.indexOf((char)92)<0 && n.indexOf((char)0)<0 && n.indexOf((char)10)<0 &&
               n.indexOf((char)13)<0;
    }
    private static class Node {
        final String id,path; final int depth;
        Node(String i,String p,int d){id=i;path=p;depth=d;}
    }
    // null means default folder. Empty means selected folder is empty/unavailable.
    public synchronized String[] scanGameFolder() {
        files.clear();
        String selected=prefs().getString(KEY,null);
        if(selected==null) return null;
        try {
            Uri tree=Uri.parse(selected);
            if(!"com.android.externalstorage.documents".equals(tree.getAuthority())) return new String[0];
            ArrayDeque<Node> queue=new ArrayDeque<>();
            HashSet<String> seen=new HashSet<>();
            HashSet<String> ambiguous=new HashSet<>();
            queue.add(new Node(DocumentsContract.getTreeDocumentId(tree),"",0));
            int visited=0,entries=0;
            long deadline=android.os.SystemClock.elapsedRealtime()+15000;
            String[] projection={DocumentsContract.Document.COLUMN_DOCUMENT_ID,DocumentsContract.Document.COLUMN_DISPLAY_NAME,DocumentsContract.Document.COLUMN_MIME_TYPE};
            while(!queue.isEmpty() && visited<256 && entries<4096 && android.os.SystemClock.elapsedRealtime()<deadline) {
                Node n=queue.removeFirst();
                if(!seen.add(n.id)) continue;
                visited++;
                Uri children=DocumentsContract.buildChildDocumentsUriUsingTree(tree,n.id);
                try(Cursor c=getContentResolver().query(children,projection,null,null,null)) {
                    if(c==null) continue;
                    while(c.moveToNext() && entries++<4096 && android.os.SystemClock.elapsedRealtime()<deadline) {
                        String id=c.getString(0), name=c.getString(1), mime=c.getString(2);
                        if(id==null || !safeName(name)) continue;
                        String rel=n.path+name;
                        if(rel.length()>700) continue;
                        if(DocumentsContract.Document.MIME_TYPE_DIR.equals(mime)) {
                            if(n.depth<8 && queue.size()<256 && !name.equalsIgnoreCase("kh_game_cache")) queue.add(new Node(id,rel+"/",n.depth+1));
                        } else if(eligible(name)) {
                            String key=PREFIX+rel, lower=key.toLowerCase(Locale.ROOT);
                            if(ambiguous.contains(lower)) continue;
                            if(files.containsKey(key)) { files.remove(key); ambiguous.add(lower); }
                            else files.put(key,DocumentsContract.buildDocumentUriUsingTree(tree,id));
                        }
                    }
                }
            }
            return files.keySet().toArray(new String[0]);
        } catch(RuntimeException e) { files.clear(); return new String[0]; }
    }
    // Each native fopen obtains a fresh seekable fd, never copies whole game files.
    public synchronized int openGameFile(String key) {
        Uri uri=files.get(key);
        if(uri==null) return -1;
        try(ParcelFileDescriptor p=getContentResolver().openFileDescriptor(uri,"r")) {
            return p==null ? -1 : p.detachFd();
        } catch(Exception e) { return -1; }
    }
}
